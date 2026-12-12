llama: smollm-135m-instruct-add-basics-q8_0.gguf freefont-20120503
	cmake -S . -B build --toolchain=/sdk_dir/package/webrogue-sdk/share/cmake/wasi-sdk-p3.cmake -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DDawn_DIR=/sdk_dir/package/webrogue-sdk/opt/wasip3/lib/cmake/dawn_webgpu_cpp
	cmake --build build --target=main

clean:
	rm -rf build

smollm-135m-instruct-add-basics-q8_0.gguf:
	wget https://huggingface.co/HuggingFaceTB/smollm-135M-instruct-v0.2-Q8_0-GGUF/resolve/main/smollm-135m-instruct-add-basics-q8_0.gguf -O smollm-135m-instruct-add-basics-q8_0.gguf

freefont-20120503:
	# Hell yeah, 2012
	wget https://ftp.gnu.org/gnu/freefont/freefont-ttf-20120503.zip -O freefont-ttf-20120503.zip
	unzip freefont-ttf-20120503
