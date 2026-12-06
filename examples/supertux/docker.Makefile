BUILD_TYPE=Release

build_supertux:
	cmake -S supertux -B supertux/build --toolchain=/sdk_dir/package/webrogue-sdk/share/cmake/wasi-sdk-p3.cmake -DCMAKE_BUILD_TYPE=$(BUILD_TYPE) -DENABLE_OPENGL=OFF -DUSE_STATIC_SIMPLESQUIRREL=ON -DENABLE_NETWORKING=OFF
	cmake --build supertux/build --target=supertux2

clean:
