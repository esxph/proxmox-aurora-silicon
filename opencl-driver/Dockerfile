# Builds only the OpenCL part of Aurora's Mesa, with our change
FROM debian:forky
RUN sed -i 's/^Types: deb$/Types: deb deb-src/' /etc/apt/sources.list.d/debian.sources && apt-get update \
 && apt-get -y build-dep --no-install-recommends mesa \
 && apt-get install -y --no-install-recommends git ca-certificates llvm-21-dev libclang-21-dev libclang-cpp21-dev clang-21 \
    libllvmspirvlib-21-dev libclc-21 libclc-21-dev
COPY aurora-opencl-m4.patch /
RUN git init -q /mesa && cd /mesa && git fetch -q --depth 1 https://github.com/aurora-silicon/mesa c76997b0cded158bbfcf5f869de1163388816894 \
 && git checkout -q FETCH_HEAD && git apply /aurora-opencl-m4.patch \
 && printf "[binaries]\nllvm-config = '/usr/lib/llvm-21/bin/llvm-config'\n" > /llvm.ini \
 && meson setup /b --native-file /llvm.ini --prefix=/opt/mesa --buildtype=debugoptimized -Db_ndebug=true -Dplatforms= -Dglx=disabled \
    -Degl=disabled -Dgbm=disabled -Dgles1=disabled -Dgles2=disabled -Dopengl=false -Dgallium-drivers=aurora -Dvulkan-drivers= \
    -Dgallium-rusticl=true -Dllvm=enabled -Dmesa-clc=enabled -Dprecomp-compiler=enabled -Dgallium-va=disabled -Dvideo-codecs= \
    -Dbuild-tests=false \
 && ninja -C /b && strip --strip-debug -o /libRusticlOpenCL.so /b/src/gallium/targets/rusticl/libRusticlOpenCL.so.1.0.0
