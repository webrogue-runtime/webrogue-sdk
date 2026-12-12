// Simple-chat (llama.cpp/examples/simple-chat) with an SDL3 software-rendered GUI.
//
// Rendering is pure SDL_Renderer software: no OpenGL/Vulkan window. Text is
// drawn with SDL_ttf (FreeSans, mapped in next to the model) and falls back
// to SDL_RenderDebugText when no font file is found.
//
// There is no worker thread (the target is single-threaded WASI), so
// generation is interleaved with the event loop: one decode step per frame.
// The window therefore stays responsive (and generation can be cancelled)
// while tokens stream into the chat history.

#include "llama.h"

#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>

#include <clocale>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

const SDL_Color kColUserHeader{120, 220, 120, 255};
const SDL_Color kColAssistantHeader{255, 200, 80, 255};
const SDL_Color kColBody{235, 235, 235, 255};
const SDL_Color kColDim{160, 160, 170, 255};
const SDL_Color kColBg{24, 24, 28, 255};
const SDL_Color kColBar{40, 40, 48, 255};
const SDL_Color kColInputBg{32, 32, 38, 255};
const SDL_Color kColBorder{90, 90, 100, 255};
const SDL_Color kColButton{70, 90, 70, 255};
const SDL_Color kColButtonStop{110, 60, 60, 255};

struct DisplayMsg {
    std::string role;    // "user", "assistant", or "" for a notice/welcome line
    std::string content;
};

struct LlmMsg {
    std::string role;
    std::string content;
};

struct LayoutLine {
    std::string text;
    SDL_Color color;
    int height = 0;
    int gap_after = 0;
};

struct TexEntry {
    SDL_Texture *tex = nullptr;
    int w = 0;
    int h = 0;
};

// length in bytes of the UTF-8 codepoint starting at c
size_t utf8_len(char c) {
    unsigned char u = static_cast<unsigned char>(c);
    if ((u & 0x80) == 0) return 1;
    if ((u & 0xE0) == 0xC0) return 2;
    if ((u & 0xF0) == 0xE0) return 3;
    if ((u & 0xF8) == 0xF0) return 4;
    return 1;
}

size_t utf8_next(const std::string &s, size_t pos) {
    if (pos >= s.size()) return s.size();
    size_t len = std::min(utf8_len(s[pos]), s.size() - pos);
    return pos + len;
}

size_t utf8_prev(const std::string &s, size_t pos) {
    if (pos == 0 || pos > s.size()) return 0;
    size_t i = pos - 1;
    while (i > 0 && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) i--;
    return i;
}

bool starts_with_space(const std::string &s, size_t pos) {
    return pos < s.size() && s[pos] == ' ';
}

std::string rtrim_spaces(std::string s) {
    while (!s.empty() && s.back() == ' ') s.pop_back();
    return s;
}

// fill the batch with tokens at consecutive positions starting from pos_0, output logits only for the last one
void batch_set_tokens(llama_batch_ext *batch, const llama_token *tokens, int32_t n_tokens, llama_pos pos_0) {
    llama_batch_ext_clear(batch);
    for (int32_t i = 0; i < n_tokens; ++i) {
        const int32_t idx = llama_batch_ext_add_token(batch, 0, tokens[i]);
        const llama_pos pos = pos_0 + i;
        llama_batch_ext_set_pos(batch, idx, &pos);
    }
    llama_batch_ext_set_output_logits(batch, n_tokens - 1, true);
}

void print_usage(const char *prog) {
    printf("\nexample usage:\n");
    printf("\n    %s -m model.gguf [-c context_size] [-ngl n_gpu_layers] [-n max_tokens] [initial prompt]\n", prog);
    printf("\n    GUI chat (SDL3, software rendering); Enter sends, Shift+Enter inserts a newline,\n");
    printf("\n    Esc stops generation, mouse wheel / PageUp / PageDown scroll the history.\n");
    printf("\n");
    printf("\n");
}

struct App {
    // SDL
    SDL_Window *window = nullptr;
    SDL_Renderer *renderer = nullptr;
    TTF_Font *font = nullptr;
    int font_height = 16;
    std::unordered_map<std::string, TexEntry> tex_cache;

    // llama
    llama_model *model = nullptr;
    llama_context *ctx = nullptr;
    llama_sampler *smpl = nullptr;
    llama_batch_ext *batch = nullptr;
    const llama_vocab *vocab = nullptr;
    const char *chat_template = nullptr;
    int n_ctx = 2048;
    int max_tokens = 512;
    bool model_broken = false;

    // conversation
    std::vector<DisplayMsg> display;
    std::vector<LlmMsg> llm_msgs;
    std::vector<char> formatted;
    int prev_len = 0;

    // generation state (advanced one token per frame)
    enum class Phase { Idle, Generating };
    Phase phase = Phase::Idle;
    std::vector<llama_token> pending_tokens; // prompt tokens first, then the last sampled token
    int generated_count = 0;

    // input box
    std::string input;
    size_t cursor = 0; // byte offset, always on a codepoint boundary

    // layout / scroll
    std::vector<LayoutLine> lines;
    int lines_width = -1;
    Uint64 layout_revision = 0;
    Uint64 built_revision = static_cast<Uint64>(-1);
    int scroll_px = 0;
    bool stick_to_bottom = true;
    SDL_FRect send_rect{0, 0, 0, 0};
    SDL_FRect stop_rect{0, 0, 0, 0};

    int text_width(const std::string &s) const {
        if (s.empty()) return 0;
        if (!font) return static_cast<int>(s.size()) * 8;
        int w = 0, h = 0;
        if (!TTF_GetStringSize(font, s.c_str(), s.size(), &w, &h)) return static_cast<int>(s.size()) * 8;
        return w;
    }

    TexEntry *texture_for(const std::string &text, SDL_Color color) {
        if (!font || text.empty()) return nullptr;
        std::string key;
        key.reserve(text.size() + 16);
        key.push_back(static_cast<char>(color.r));
        key.push_back(static_cast<char>(color.g));
        key.push_back(static_cast<char>(color.b));
        key += text;
        auto it = tex_cache.find(key);
        if (it != tex_cache.end()) return &it->second;
        SDL_Surface *surf = TTF_RenderText_Solid(font, text.c_str(), text.size(), color);
        if (!surf) return nullptr;
        TexEntry entry;
        entry.tex = SDL_CreateTextureFromSurface(renderer, surf);
        entry.w = surf->w;
        entry.h = surf->h;
        SDL_DestroySurface(surf);
        if (!entry.tex) return nullptr;
        auto inserted = tex_cache.emplace(std::move(key), entry);
        return &inserted.first->second;
    }

    void clear_texture_cache() {
        for (auto &kv : tex_cache) {
            if (kv.second.tex) SDL_DestroyTexture(kv.second.tex);
        }
        tex_cache.clear();
    }

    void draw_text(float x, float y, const std::string &text, SDL_Color color) {
        if (text.empty()) return;
        TexEntry *entry = texture_for(text, color);
        if (entry) {
            SDL_FRect dst{x, y, static_cast<float>(entry->w), static_cast<float>(entry->h)};
            SDL_RenderTexture(renderer, entry->tex, nullptr, &dst);
            return;
        }
        // no font: built-in debug font, tinted with the current draw color
        SDL_SetRenderDrawColor(renderer, color.r, color.g, color.b, color.a);
        SDL_RenderDebugText(renderer, x, y, text.c_str());
    }

    // greedy word wrap for one paragraph; spaces inside the line are kept
    // so indented (code) output stays indented, the wrap space is dropped
    void wrap_paragraph(const std::string &para, int max_w, std::vector<std::string> &out) const {
        if (max_w <= 0) max_w = 1;
        if (para.empty()) {
            out.push_back("");
            return;
        }
        size_t start = 0;
        while (start < para.size()) {
            size_t i = start;        // first codepoint that does not fit
            size_t last_break = start;
            bool overflow = false;
            while (i < para.size()) {
                size_t next = utf8_next(para, i);
                if (text_width(para.substr(start, next - start)) > max_w) {
                    overflow = true;
                    break;
                }
                i = next;
                if (para[i - 1] == ' ') last_break = i - 1; // break here, dropping the space
            }
            if (!overflow) {
                out.push_back(rtrim_spaces(para.substr(start)));
                return;
            }
            size_t emit_end;
            size_t next_start;
            if (last_break > start) {
                emit_end = last_break;
                next_start = last_break + 1;
                while (starts_with_space(para, next_start)) next_start++;
            } else {
                // single word longer than the line: hard-break at a codepoint
                emit_end = (i > start) ? i : utf8_next(para, start);
                next_start = emit_end;
            }
            out.push_back(rtrim_spaces(para.substr(start, emit_end - start)));
            start = next_start;
        }
    }

    void wrap_text(const std::string &text, int max_w, std::vector<std::string> &out) const {
        size_t pos = 0;
        while (true) {
            size_t nl = text.find('\n', pos);
            std::string para = (nl == std::string::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
            wrap_paragraph(para, max_w, out);
            if (nl == std::string::npos) break;
            pos = nl + 1;
            if (pos > text.size()) break;
            if (pos == text.size()) {
                out.push_back("");
                break;
            }
        }
    }

    void rebuild_layout(int content_width) {
        lines.clear();
        std::vector<std::string> wrapped;
        for (const auto &msg : display) {
            if (msg.role == "user" || msg.role == "assistant") {
                LayoutLine header;
                header.text = (msg.role == "user") ? "You" : "Assistant";
                header.color = (msg.role == "user") ? kColUserHeader : kColAssistantHeader;
                header.height = font_height;
                header.gap_after = 2;
                lines.push_back(header);
            }
            wrapped.clear();
            wrap_text(msg.content, content_width, wrapped);
            SDL_Color color = (msg.role == "assistant") ? kColBody : (msg.role == "user") ? kColBody : kColDim;
            for (const auto &line : wrapped) {
                LayoutLine l;
                l.text = line;
                l.color = color;
                l.height = font_height;
                lines.push_back(l);
            }
            if (!lines.empty()) lines.back().gap_after = 12;
        }
        lines_width = content_width;
        built_revision = layout_revision;
    }

    int total_content_height() const {
        int total = 0;
        for (const auto &l : lines) total += l.height + l.gap_after;
        return total;
    }

    void mark_dirty() { layout_revision++; }

    void insert_at_cursor(const std::string &text) {
        std::string clean;
        for (size_t i = 0; i < text.size();) {
            size_t next = utf8_next(text, i);
            char c = text[i];
            if (c == '\t') {
                clean += "    ";
            } else if (c == '\r') {
                // drop; paste line endings use '\n'
            } else if ((static_cast<unsigned char>(c) >= 0x20 && c != 0x7F) || c == '\n') {
                clean.append(text, i, next - i);
            }
            i = next;
        }
        input.insert(cursor, clean);
        cursor += clean.size();
    }

    void finish_generation(const std::string &display_notice) {
        if (phase != Phase::Generating) return;
        std::string final_content = display.empty() ? std::string() : display.back().content;
        llm_msgs.push_back({"assistant", final_content});
        if (chat_template && !llm_msgs.empty()) {
            std::vector<llama_chat_message> cms;
            cms.reserve(llm_msgs.size());
            for (const auto &m : llm_msgs) cms.push_back({m.role.c_str(), m.content.c_str()});
            int len = llama_chat_apply_template(chat_template, cms.data(), cms.size(), false, nullptr, 0);
            if (len >= 0) prev_len = len;
        }
        if (!display_notice.empty() && !display.empty()) {
            if (!display.back().content.empty() && display.back().content.back() != '\n') {
                display.back().content += "\n";
            }
            display.back().content += display_notice;
        }
        pending_tokens.clear();
        generated_count = 0;
        phase = Phase::Idle;
        mark_dirty();
    }

    void fail_generation(const std::string &what) {
        model_broken = true;
        finish_generation(what);
    }

    // tokenize the delta prompt (same bookkeeping as simple-chat) and start streaming
    bool try_send() {
        if (phase != Phase::Idle || model_broken || !model || !ctx) return false;
        std::string user = rtrim_spaces(input);
        while (!user.empty() && (user.back() == '\n' || user.back() == ' ')) user.pop_back();
        if (user.empty()) return false;

        display.push_back({"user", user});
        llm_msgs.push_back({"user", user});
        input.clear();
        cursor = 0;

        std::string prompt;
        if (chat_template) {
            std::vector<llama_chat_message> cms;
            cms.reserve(llm_msgs.size());
            for (const auto &m : llm_msgs) cms.push_back({m.role.c_str(), m.content.c_str()});
            int new_len = llama_chat_apply_template(chat_template, cms.data(), cms.size(), true, formatted.data(), (int) formatted.size());
            if (new_len > (int) formatted.size()) {
                formatted.resize(new_len);
                new_len = llama_chat_apply_template(chat_template, cms.data(), cms.size(), true, formatted.data(), (int) formatted.size());
            }
            if (new_len < 0 || new_len < prev_len) {
                fail_generation("[error: failed to apply the chat template - restart the app]");
                return false;
            }
            prompt.assign(formatted.begin() + prev_len, formatted.begin() + new_len);
        } else {
            prompt = user;
        }

        const bool is_first = llama_memory_seq_pos_max(llama_get_memory(ctx), 0) == -1;
        const int n_prompt_tokens = -llama_tokenize(vocab, prompt.c_str(), prompt.size(), nullptr, 0, is_first, true);
        if (n_prompt_tokens <= 0) {
            fail_generation("[error: failed to tokenize the prompt - restart the app]");
            return false;
        }
        pending_tokens.assign(n_prompt_tokens, 0);
        if (llama_tokenize(vocab, prompt.c_str(), prompt.size(), pending_tokens.data(), (int) pending_tokens.size(), is_first, true) < 0) {
            fail_generation("[error: failed to tokenize the prompt - restart the app]");
            return false;
        }

        display.push_back({"assistant", ""});
        generated_count = 0;
        phase = Phase::Generating;
        stick_to_bottom = true;
        mark_dirty();
        return true;
    }

    // one decode step; called once per frame while generating
    void step_generation() {
        if (phase != Phase::Generating || pending_tokens.empty()) return;

        const int n_ctx_used = llama_memory_seq_pos_max(llama_get_memory(ctx), 0) + 1;
        if (n_ctx_used + (int) pending_tokens.size() > llama_n_ctx(ctx)) {
            finish_generation("[context size exceeded]");
            return;
        }

        batch_set_tokens(batch, pending_tokens.data(), (int32_t) pending_tokens.size(), n_ctx_used);
        if (llama_process(ctx, LLAMA_PROCESS_TYPE_DECODE, batch) != 0) {
            fail_generation("[error: failed to decode - restart the app]");
            return;
        }

        llama_token new_token_id = llama_sampler_sample(smpl, ctx, -1);
        if (llama_vocab_is_eog(vocab, new_token_id)) {
            finish_generation("");
            return;
        }

        char buf[256];
        int n = llama_token_to_piece(vocab, new_token_id, buf, sizeof(buf), 0, true);
        if (n < 0) {
            fail_generation("[error: failed to convert token to piece - restart the app]");
            return;
        }
        if (!display.empty()) display.back().content.append(buf, n);
        generated_count++;
        mark_dirty();

        if (max_tokens > 0 && generated_count >= max_tokens) {
            finish_generation("[max tokens reached]");
            return;
        }
        pending_tokens.assign(1, new_token_id);
    }

    void fill_rect(const SDL_FRect &rect, SDL_Color color) {
        SDL_SetRenderDrawColor(renderer, color.r, color.g, color.b, color.a);
        SDL_RenderFillRect(renderer, &rect);
    }

    void draw_button(const SDL_FRect &rect, const char *label, SDL_Color bg) {
        fill_rect(rect, bg);
        SDL_SetRenderDrawColor(renderer, kColBorder.r, kColBorder.g, kColBorder.b, kColBorder.a);
        SDL_RenderRect(renderer, &rect);
        int tw = text_width(label);
        draw_text(rect.x + (rect.w - tw) / 2.0f, rect.y + (rect.h - font_height) / 2.0f, label, kColBody);
    }

    // returns rects for the Send/Stop button via members, draws one full frame
    void draw() {
        int win_w = 800, win_h = 600;
        SDL_GetRenderOutputSize(renderer, &win_w, &win_h);
        const int pad = 12;
        const int header_h = 38;
        const int input_h = 96;
        const int hist_y = header_h;
        const int hist_h = std::max(10, win_h - header_h - input_h);
        const int content_w = std::max(20, win_w - 2 * pad);

        if (built_revision != layout_revision || lines_width != content_w) {
            rebuild_layout(content_w);
        }

        SDL_SetRenderDrawColor(renderer, kColBg.r, kColBg.g, kColBg.b, kColBg.a);
        SDL_RenderClear(renderer);

        // header bar
        SDL_FRect header{0, 0, (float) win_w, (float) header_h};
        fill_rect(header, kColBar);
        draw_text(pad, (header_h - font_height) / 2.0f, "llama.cpp chat", kColBody);

        std::string status;
        if (model_broken) {
            status = "error - restart the app";
        } else if (phase == Phase::Generating) {
            status = "generating... (Esc to stop)";
        } else if (!ctx) {
            status = "loading model...";
        } else {
            status = "Enter: send - Shift+Enter: new line - wheel: scroll";
        }
        int btn_w = 92, btn_h = 26;
        float btn_x = win_w - pad - btn_w;
        float btn_y = (header_h - btn_h) / 2.0f;
        int status_w = text_width(status);
        draw_text(btn_x - 10 - status_w, (header_h - font_height) / 2.0f, status,
                  (phase == Phase::Generating) ? kColAssistantHeader : kColDim);
        if (phase == Phase::Generating) {
            stop_rect = SDL_FRect{btn_x, btn_y, (float) btn_w, (float) btn_h};
            draw_button(stop_rect, "Stop", kColButtonStop);
        } else if (ctx && !input.empty()) {
            send_rect = SDL_FRect{btn_x, btn_y, (float) btn_w, (float) btn_h};
            draw_button(send_rect, "Send", kColButton);
        }

        // chat history, scrolled
        const int total_h = total_content_height();
        const int max_scroll = std::max(0, total_h - (hist_h - 2 * pad));
        if (stick_to_bottom) scroll_px = max_scroll;
        scroll_px = std::clamp(scroll_px, 0, max_scroll);

        SDL_Rect clip{0, hist_y, win_w, hist_h};
        SDL_SetRenderClipRect(renderer, &clip);
        int y = hist_y + pad - scroll_px;
        for (const auto &line : lines) {
            if (y + line.height >= hist_y && y <= hist_y + hist_h) {
                draw_text(pad, static_cast<float>(y), line.text, line.color);
            }
            y += line.height + line.gap_after;
        }
        if (phase == Phase::Generating && (SDL_GetTicks() / 500 % 2 == 0)) {
            draw_text(pad, static_cast<float>(y - font_height - 12), "...", kColAssistantHeader);
        }
        SDL_SetRenderClipRect(renderer, nullptr);

        // input box
        SDL_FRect input_box{(float) pad, (float) (win_h - input_h + pad), (float) (win_w - 2 * pad), (float) (input_h - 2 * pad)};
        fill_rect(input_box, kColInputBg);
        SDL_SetRenderDrawColor(renderer, kColBorder.r, kColBorder.g, kColBorder.b, kColBorder.a);
        SDL_RenderRect(renderer, &input_box);

        SDL_Rect input_clip{(int) input_box.x, (int) input_box.y, (int) input_box.w, (int) input_box.h};
        SDL_SetRenderClipRect(renderer, &input_clip);
        if (input.empty()) {
            draw_text(input_box.x + 8, input_box.y + 8,
                      model_broken ? "restart the app to chat again" : "Type a message, press Enter to send...",
                      kColDim);
        } else {
            std::vector<std::string> input_lines;
            wrap_text(input, (int) input_box.w - 16, input_lines);
            // keep the line containing the cursor (and a few above) visible
            std::vector<std::string> prefix_lines;
            wrap_text(input.substr(0, cursor), (int) input_box.w - 16, prefix_lines);
            int cursor_line = prefix_lines.empty() ? 0 : (int) prefix_lines.size() - 1;
            if (input.back() == '\n' && cursor == input.size()) cursor_line = (int) input_lines.size() - 1;
            int shown = (int) input_box.h / (font_height + 2);
            int first = std::max(0, std::min(cursor_line, (int) input_lines.size() - 1) - shown + 1);
            first = std::max(0, std::min(first, std::max(0, (int) input_lines.size() - shown)));
            bool blink = (SDL_GetTicks() / 500 % 2 == 0);
            for (int li = first; li < (int) input_lines.size() && li < first + shown; li++) {
                float ly = input_box.y + 8 + (li - first) * (font_height + 2);
                draw_text(input_box.x + 8, ly, input_lines[li], kColBody);
                if (blink && li == cursor_line) {
                    // width of the wrapped prefix segment on the cursor line;
                    // wrapping is deterministic, so the full-line wrap agrees
                    int prefix_len = prefix_lines.empty() ? 0 : text_width(prefix_lines.back());
                    SDL_FRect caret{input_box.x + 8 + static_cast<float>(prefix_len), ly, 2.0f, (float) font_height};
                    fill_rect(caret, kColBody);
                }
            }
        }
        SDL_SetRenderClipRect(renderer, nullptr);

        SDL_RenderPresent(renderer);
    }

    bool point_in(const SDL_FRect &rect, float x, float y) const {
        return x >= rect.x && x < rect.x + rect.w && y >= rect.y && y < rect.y + rect.h;
    }

    void handle_event(const SDL_Event &event, bool &quit) {
        switch (event.type) {
            case SDL_EVENT_QUIT:
                quit = true;
                break;
            case SDL_EVENT_RENDER_DEVICE_RESET:
                clear_texture_cache();
                break;
            case SDL_EVENT_MOUSE_WHEEL: {
                int delta = event.wheel.y > 0 ? -3 : 3;
                if (event.wheel.y != 0) {
                    scroll_px += delta * font_height;
                    stick_to_bottom = false;
                    if (event.wheel.direction == SDL_MOUSEWHEEL_FLIPPED) scroll_px -= 2 * delta * font_height;
                }
                break;
            }
            case SDL_EVENT_MOUSE_BUTTON_DOWN: {
                if (event.button.button == SDL_BUTTON_LEFT) {
                    if (phase == Phase::Generating && point_in(stop_rect, event.button.x, event.button.y)) {
                        finish_generation("[stopped]");
                    } else if (phase == Phase::Idle && point_in(send_rect, event.button.x, event.button.y)) {
                        try_send();
                    }
                }
                break;
            }
            case SDL_EVENT_TEXT_INPUT:
                if (event.text.text) insert_at_cursor(event.text.text);
                break;
            case SDL_EVENT_KEY_DOWN: {
                SDL_Keycode key = event.key.key;
                bool ctrl = (event.key.mod & SDL_KMOD_CTRL) != 0;
                bool shift = (event.key.mod & SDL_KMOD_SHIFT) != 0;
                if (key == SDLK_ESCAPE) {
                    if (phase == Phase::Generating) finish_generation("[stopped]");
                    else { input.clear(); cursor = 0; }
                    break;
                }
                if (key == SDLK_PAGEUP) { scroll_px -= 10 * font_height; stick_to_bottom = false; break; }
                if (key == SDLK_PAGEDOWN) { scroll_px += 10 * font_height; break; }
                if (key == SDLK_HOME || (ctrl && key == SDLK_A)) { cursor = 0; break; }
                if (key == SDLK_END || (ctrl && key == SDLK_E)) { cursor = input.size(); break; }
                if (ctrl && key == SDLK_U) { input.clear(); cursor = 0; break; }
                if (ctrl && key == SDLK_K) { input.erase(cursor); break; }
                if (ctrl && key == SDLK_W) {
                    size_t end = cursor;
                    while (end > 0 && input[utf8_prev(input, end)] == ' ') end = utf8_prev(input, end);
                    while (end > 0 && input[utf8_prev(input, end)] != ' ') end = utf8_prev(input, end);
                    input.erase(end, cursor - end);
                    cursor = end;
                    break;
                }
                if (ctrl) break;
                switch (key) {
                    case SDLK_RETURN:
                    case SDLK_KP_ENTER:
                        if (shift) insert_at_cursor("\n");
                        else try_send();
                        break;
                    case SDLK_BACKSPACE:
                        if (cursor > 0) {
                            size_t prev = utf8_prev(input, cursor);
                            input.erase(prev, cursor - prev);
                            cursor = prev;
                        }
                        break;
                    case SDLK_DELETE:
                        if (cursor < input.size()) {
                            size_t next = utf8_next(input, cursor);
                            input.erase(cursor, next - cursor);
                        }
                        break;
                    case SDLK_LEFT:
                        cursor = utf8_prev(input, cursor);
                        break;
                    case SDLK_RIGHT:
                        cursor = utf8_next(input, cursor);
                        break;
                    default:
                        break;
                }
                break;
            }
            default:
                break;
        }
    }
};

TTF_Font *open_font() {
    const char *candidates[] = {
        "/app/FreeSans.ttf",
        "/data/FreeSans.ttf",
        "FreeSans.ttf",
        "../sdl_dev/FreeSans.ttf",
        "/usr/share/fonts/truetype/freefont/FreeSans.ttf",
        "/usr/share/fonts/TTF/FreeSans.ttf",
        nullptr,
    };
    for (int i = 0; candidates[i]; i++) {
        TTF_Font *font = TTF_OpenFont(candidates[i], 20.0f);
        if (font) {
            SDL_Log("loaded font %s", candidates[i]);
            return font;
        }
    }
    SDL_Log("no font found, falling back to SDL debug text");
    return nullptr;
}

} // namespace

int main(int argc, char **argv) {
    std::setlocale(LC_NUMERIC, "C");

    App app;
    std::string model_path = "/data/smollm-135m-instruct-add-basics-q8_0.gguf";
    int ngl = 99;
    std::string initial_prompt;

    for (int i = 1; i < argc; i++) {
        try {
            if (strcmp(argv[i], "-m") == 0) {
                if (i + 1 >= argc) { print_usage(argv[0]); return 1; }
                model_path = argv[++i];
            } else if (strcmp(argv[i], "-c") == 0) {
                if (i + 1 >= argc) { print_usage(argv[0]); return 1; }
                app.n_ctx = std::stoi(argv[++i]);
            } else if (strcmp(argv[i], "-n") == 0) {
                if (i + 1 >= argc) { print_usage(argv[0]); return 1; }
                app.max_tokens = std::stoi(argv[++i]);
            } else if (strcmp(argv[i], "-ngl") == 0) {
                if (i + 1 >= argc) { print_usage(argv[0]); return 1; }
                ngl = std::stoi(argv[++i]);
            } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
                print_usage(argv[0]);
                return 0;
            } else if (argv[i][0] == '-') {
                fprintf(stderr, "error: unknown option %s\n", argv[i]);
                print_usage(argv[0]);
                return 1;
            } else {
                // positional: prefill the input box (press Enter to send)
                if (!initial_prompt.empty()) initial_prompt += ' ';
                initial_prompt += argv[i];
            }
        } catch (std::exception &e) {
            fprintf(stderr, "error: %s\n", e.what());
            print_usage(argv[0]);
            return 1;
        }
    }
    if (app.n_ctx <= 0) app.n_ctx = 2048;

    // only print errors (chat goes to the window, not stdout)
    llama_log_set([](enum ggml_log_level level, const char *text, void *) {
        if (level >= GGML_LOG_LEVEL_ERROR) fprintf(stderr, "%s", text);
    }, nullptr);

    // --- SDL3, software rendering only (no OpenGL/Vulkan) ---
    SDL_SetHint(SDL_HINT_RENDER_DRIVER, "software");
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        SDL_Log("SDL_Init failed: %s", SDL_GetError());
        return 1;
    }
    if (!SDL_CreateWindowAndRenderer("llama.cpp chat", 800, 600, SDL_WINDOW_RESIZABLE, &app.window, &app.renderer)) {
        SDL_Log("Couldn't create window or renderer: %s", SDL_GetError());
        SDL_Quit();
        return 1;
    }
    SDL_SetRenderVSync(app.renderer, true);

    if (!TTF_Init()) {
        SDL_Log("TTF_Init failed: %s", SDL_GetError());
    }
    app.font = open_font();
    app.font_height = app.font ? std::max(8, TTF_GetFontHeight(app.font)) : 16;
    SDL_StartTextInput(app.window);

    app.display.push_back({"", "llama.cpp simple-chat, SDL3 software rendering.\nType below and press Enter. Esc stops a reply."});

    // show the window before the (blocking) model load
    app.draw();
    {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            bool quit = false;
            app.handle_event(event, quit);
            if (quit) {
                SDL_DestroyRenderer(app.renderer);
                SDL_DestroyWindow(app.window);
                TTF_Quit();
                SDL_Quit();
                return 0;
            }
        }
    }

    llama_backend_init();

    llama_model_params model_params = llama_model_default_params();
    model_params.n_gpu_layers = ngl;
    app.model = llama_model_load_from_file(model_path.c_str(), model_params);
    if (!app.model) {
        fprintf(stderr, "%s: error: unable to load model\n", __func__);
        app.model_broken = true;
        app.display.push_back({"", "error: unable to load model: " + model_path});
    } else {
        app.vocab = llama_model_get_vocab(app.model);
        app.chat_template = llama_model_chat_template(app.model, nullptr);

        llama_context_params ctx_params = llama_context_default_params();
        ctx_params.n_ctx = app.n_ctx;
        ctx_params.n_batch = app.n_ctx;
        app.ctx = llama_init_from_model(app.model, ctx_params);
        if (!app.ctx) {
            fprintf(stderr, "%s: error: failed to create the llama_context\n", __func__);
            app.model_broken = true;
            app.display.push_back({"", "error: failed to create the llama context"});
        }
    }

    if (app.ctx) {
        app.smpl = llama_sampler_chain_init(llama_sampler_chain_default_params());
        llama_sampler_chain_add(app.smpl, llama_sampler_init_min_p(0.05f, 1));
        llama_sampler_chain_add(app.smpl, llama_sampler_init_temp(0.8f));
        llama_sampler_chain_add(app.smpl, llama_sampler_init_dist(LLAMA_DEFAULT_SEED));
        app.batch = llama_batch_ext_init(app.ctx);
        app.formatted.assign(app.n_ctx, 0);
        if (!app.chat_template) {
            app.display.push_back({"", "note: model has no chat template, prompts are sent raw"});
        }
    }

    if (!initial_prompt.empty()) {
        app.input = initial_prompt;
        app.cursor = app.input.size();
    }
    app.mark_dirty();

    // --- main loop: poll events, advance generation by one token, draw ---
    bool quit = false;
    while (!quit) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            app.handle_event(event, quit);
        }
        if (quit) break;
        if (app.phase == App::Phase::Generating) {
            app.step_generation();
        }
        app.draw();
        if (app.phase == App::Phase::Idle) SDL_Delay(16);
    }

    // free resources (same order as simple-chat)
    if (app.batch) llama_batch_ext_free(app.batch);
    if (app.smpl) llama_sampler_free(app.smpl);
    if (app.ctx) llama_free(app.ctx);
    if (app.model) llama_model_free(app.model);
    app.clear_texture_cache();
    if (app.font) TTF_CloseFont(app.font);
    TTF_Quit();
    SDL_DestroyRenderer(app.renderer);
    SDL_DestroyWindow(app.window);
    SDL_Quit();
    return 0;
}
