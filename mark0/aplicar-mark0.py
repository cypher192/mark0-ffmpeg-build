#!/usr/bin/env python3
"""
MARK0: adapta o ffmpeg/cppbuild.sh da bytedeco (javacpp-presets 1.5.14, FFmpeg 8.1.2) para compilar o FFmpeg 8.1.4 e incluir:
  - dav1d (BSD-2): decodificador AV1 em software com várias threads (todas as plataformas);
  - AMF (MIT, só cabeçalhos): codificadores da AMD h264_amf/hevc_amf/av1_amf (Windows e Linux x86_64);
  - libvpl (MIT): sucessor do libmfx para o QSV da Intel, inclusive Arc/Xe/Core Ultra (Windows e Linux x86_64).

Uso: python3 aplicar-mark0.py <caminho do ffmpeg/cppbuild.sh>
Falha (código 1) se algum trecho esperado não for achado, para não gerar uma receita pela metade.
"""
import sys

FFMPEG_VERSION = "8.1.4"  # correção da mesma série 8.1: a interface pública é a da 8.1.2
DAV1D_VERSION = "1.5.5"
VPL_VERSION = "2.17.0"
AMF_VERSION = "1.5.3"

path = sys.argv[1]
s = open(path, encoding="utf-8").read()


def sub(old, new, count=1):
    global s
    n = s.count(old)
    if n != count:
        sys.exit(f"aplicar-mark0: esperava {count} ocorrência(s), achei {n}: {old[:90]!r}")
    s = s.replace(old, new)


# 1) Versões, downloads e extração.
# O zlib.net só guarda a versão mais nova na raiz (em 12/2026 já era a 1.4); as antigas ficam em /fossils.
sub("download https://zlib.net/$ZLIB.tar.gz $ZLIB.tar.gz\n",
    "download https://zlib.net/fossils/$ZLIB.tar.gz $ZLIB.tar.gz\n")
sub("FFMPEG_VERSION=8.1.2\n",  # a versão da receita 1.5.14 da bytedeco
    f"FFMPEG_VERSION={FFMPEG_VERSION}\n"
    f"DAV1D_VERSION={DAV1D_VERSION}\nVPL_VERSION={VPL_VERSION}\nAMF_VERSION={AMF_VERSION}\n")
sub("download https://ffmpeg.org/releases/ffmpeg-$FFMPEG_VERSION.tar.bz2 ffmpeg-$FFMPEG_VERSION.tar.bz2\n",
    "download https://ffmpeg.org/releases/ffmpeg-$FFMPEG_VERSION.tar.bz2 ffmpeg-$FFMPEG_VERSION.tar.bz2\n"
    "download https://code.videolan.org/videolan/dav1d/-/archive/$DAV1D_VERSION/dav1d-$DAV1D_VERSION.tar.gz dav1d-$DAV1D_VERSION.tar.gz\n"
    "download https://github.com/intel/libvpl/archive/refs/tags/v$VPL_VERSION.tar.gz libvpl-$VPL_VERSION.tar.gz\n"
    "download https://github.com/GPUOpen-LibrariesAndSDKs/AMF/releases/download/v$AMF_VERSION/AMF-headers-v$AMF_VERSION.tar.gz AMF-headers-v$AMF_VERSION.tar.gz\n")
sub("tar --totals -xjf ../ffmpeg-$FFMPEG_VERSION.tar.bz2\n",
    "tar --totals -xjf ../ffmpeg-$FFMPEG_VERSION.tar.bz2\n"
    "tar --totals -xzf ../dav1d-$DAV1D_VERSION.tar.gz\n"
    "tar --totals -xzf ../libvpl-$VPL_VERSION.tar.gz\n"
    "tar --totals -xzf ../AMF-headers-v$AMF_VERSION.tar.gz\n")

# CMake 4 (MSYS2 de 2026) não aceita mais as políticas antigas que o x265 3.4 pede; com o CMake 3.x da bytedeco
# a mudança não faz diferença.
sub("sedinplace 's/bool bEnableavx512/bool bEnableavx512 = false/g' x265-*/source/common/param.h\n",
    "sedinplace 's/bool bEnableavx512/bool bEnableavx512 = false/g' x265-*/source/common/param.h\n"
    "sedinplace 's/cmake_policy(SET CMP0025 OLD)//; s/cmake_policy(SET CMP0054 OLD)//' x265-*/source/CMakeLists.txt\n")

# 2) Funções de compilação, definidas depois do PATH com o nasm novo.
sub("export PKG_CONFIG_PATH=$INSTALL_PATH/lib/pkgconfig/\n",
    "export PKG_CONFIG_PATH=$INSTALL_PATH/lib/pkgconfig/\n"
    r'''
# ---- MARK0: dav1d, AMF e libvpl ----
# dav1d estático; argumentos extras vão para o meson (arquivo de compilação cruzada, por exemplo).
mark0_dav1d() {
    echo ""
    echo "--------------------"
    echo "Building dav1d"
    echo "--------------------"
    echo ""
    cd $INSTALL_PATH/dav1d-$DAV1D_VERSION
    meson setup build --prefix=$INSTALL_PATH --libdir=lib --buildtype=release --default-library=static -Denable_tools=false -Denable_tests=false -Denable_examples=false "$@"
    meson compile -C build
    meson install -C build
    cd $INSTALL_PATH
}
# Só cabeçalhos: o runtime (amfrt64) vem no driver da AMD e o FFmpeg o carrega quando precisa.
mark0_amf() {
    mkdir -p $INSTALL_PATH/include/AMF
    cp -r $INSTALL_PATH/amf-headers-v$AMF_VERSION/AMF/* $INSTALL_PATH/include/AMF/
}
# Dispatcher da libvpl, estático; argumentos extras vão para o cmake.
mark0_vpl() {
    echo ""
    echo "--------------------"
    echo "Building libvpl"
    echo "--------------------"
    echo ""
    cd $INSTALL_PATH/libvpl-$VPL_VERSION
    # no MinGW o _MSC_VER não existe (vale 0) e o libvpl redefine wcscpy_s, o que quebra o stralign.h do MinGW novo
    sedinplace 's/^#if _MSC_VER < 1400/#if defined(_MSC_VER) \&\& _MSC_VER < 1400/' libvpl/src/windows/mfx_dispatcher_defs.h || true
    mkdir -p build_release
    cd build_release
    $CMAKE "$@" -DCMAKE_INSTALL_PREFIX=$INSTALL_PATH -DCMAKE_INSTALL_LIBDIR=lib -DCMAKE_INSTALL_BINDIR=bin -DCMAKE_INSTALL_INCLUDEDIR=include -DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON -DBUILD_SHARED_LIBS=OFF -DBUILD_TOOLS=OFF -DBUILD_EXAMPLES=OFF -DINSTALL_EXAMPLES=OFF -DBUILD_TESTS=OFF -DBUILD_EXPERIMENTAL=OFF ..
    make -j $MAKEJ
    make install
    cd $INSTALL_PATH
}
''')

# 3) windows-x86_64: libvpl no lugar do mfx_dispatch, dav1d e AMF.
win = s.index("    windows-x86_64)\n")
head, tail = s[:win], s[win:]
old_mfx = (
    "        cd ../mfx_dispatch-$MFX_VERSION\n"
    "        sedinplace 's:${SOURCES}:${SOURCES} src/mfx_driver_store_loader.cpp:g' CMakeLists.txt\n"
    "        CC=\"gcc -m64\" CXX=\"g++ -m64\" $CMAKE -G \"MSYS Makefiles\" -DCMAKE_INSTALL_PREFIX=$INSTALL_PATH -DBUILD_SHARED_LIBS=OFF -DCMAKE_BUILD_TYPE=Release .\n"
    "        make -j $MAKEJ\n"
    "        make install\n"
    "        cd ../nv-codec-headers-n$NVCODEC_VERSION\n")
if tail.count(old_mfx) != 1:
    sys.exit("aplicar-mark0: bloco do mfx_dispatch do windows-x86_64 não achado")
tail = tail.replace(old_mfx,
    "        CC=\"gcc -m64\" CXX=\"g++ -m64\" mark0_vpl -G \"MSYS Makefiles\"\n"
    "        CC=\"gcc -m64\" CXX=\"g++ -m64\" mark0_dav1d\n"
    "        mark0_amf\n"
    "        cd $INSTALL_PATH/nv-codec-headers-n$NVCODEC_VERSION\n")
old_cfg = "--enable-cuda --enable-cuvid --enable-nvenc --enable-libmfx --enable-w32threads --enable-indev=dshow --target-os=mingw32 --cc=\"gcc -m64\""
if tail.count(old_cfg) != 1:
    sys.exit("aplicar-mark0: configure do windows-x86_64 não achado")
tail = tail.replace(old_cfg,
    "--enable-cuda --enable-cuvid --enable-nvenc --enable-libvpl --enable-amf --enable-libdav1d --enable-w32threads --enable-indev=dshow --target-os=mingw32 --cc=\"gcc -m64\"")
# O libvpl estático precisa do C++ e das bibliotecas do Windows que o dispatcher usa.
tail = tail.replace("-Wl,-Bdynamic -lole32 -luuid\" || cat ffbuild/config.log\n        make -j $MAKEJ\n        make install\n        ;;\n    *)",
                    "-Wl,-Bdynamic -lole32 -luuid -lsetupapi -lshlwapi -ladvapi32\" || cat ffbuild/config.log\n        make -j $MAKEJ\n        make install\n        ;;\n    *)", 1)
s = head + tail

# 4) linux-x86_64: libvpl no lugar do libmfx (mesma condição: só com libva na máquina de compilação), dav1d e AMF.
lx = s.index("    linux-x86_64)\n")
lx_end = s.index("    linux-armhf)\n")
sec = s[lx:lx_end]
old_lmfx = (
    "            cd ../mfx_dispatch-$MFX_VERSION\n"
    "            autoreconf -fiv\n"
    "            PKG_CONFIG_PATH=\"../lib/pkgconfig\" ./configure --prefix=$INSTALL_PATH --disable-shared --enable-static --enable-fast-install --with-pic --host=x86_64-linux CFLAGS=\"-m64\" CXXFLAGS=\"-m64\"\n"
    "            make -j $MAKEJ\n"
    "            make install\n"
    "            ENABLE=\"$ENABLE --enable-libmfx\"\n")
if sec.count(old_lmfx) != 1:
    sys.exit("aplicar-mark0: bloco do libmfx do linux-x86_64 não achado")
sec = sec.replace(old_lmfx,
    "            CC=\"gcc -m64\" CXX=\"g++ -m64\" mark0_vpl\n"
    "            ENABLE=\"$ENABLE --enable-libvpl --enable-vaapi\"\n")
sec = sec.replace("        cd ../nv-codec-headers-n$NVCODEC_VERSION\n",
    "        CC=\"gcc -m64\" CXX=\"g++ -m64\" mark0_dav1d\n"
    "        mark0_amf\n"
    "        cd $INSTALL_PATH/nv-codec-headers-n$NVCODEC_VERSION\n", 1)
old_lcfg = "$ENABLE_VULKAN --enable-libdrm --enable-cuda --enable-cuvid --enable-nvenc --enable-pthreads"
if sec.count(old_lcfg) != 1:
    sys.exit("aplicar-mark0: configure do linux-x86_64 não achado")
sec = sec.replace(old_lcfg, "$ENABLE_VULKAN --enable-libdrm --enable-cuda --enable-cuvid --enable-nvenc --enable-amf --enable-libdav1d --enable-pthreads")
s = s[:lx] + sec + s[lx_end:]

# 5) linux-arm64 (compilação cruzada): dav1d.
la = s.index("    linux-arm64)\n")
la_end = s.index("    linux-ppc64le)\n")
sec = s[la:la_end]
anchor = "        cd ../nv-codec-headers-n$NVCODEC_VERSION\n"
if sec.count(anchor) != 1:
    sys.exit("aplicar-mark0: âncora do linux-arm64 não achada")
sec = sec.replace(anchor,
    "        mark0_dav1d --cross-file=$INSTALL_PATH/harfbuzz-$HARFBUZZ_VERSION/linux-arm.ini\n"
    "        cd $INSTALL_PATH/nv-codec-headers-n$NVCODEC_VERSION\n")
old_acfg = "--enable-omx `#--enable-mmal` --enable-omx-rpi --enable-pthreads"
if sec.count(old_acfg) != 1:
    sys.exit("aplicar-mark0: configure do linux-arm64 não achado")
sec = sec.replace(old_acfg, "--enable-libdav1d --enable-omx `#--enable-mmal` --enable-omx-rpi --enable-pthreads")
s = s[:la] + sec + s[la_end:]

# 6) macosx-arm64 e macosx-x86_64: dav1d.
for plat, nxt, cross in (("macosx-arm64", "macosx-x86_64", "--cross-file=$INSTALL_PATH/harfbuzz-$HARFBUZZ_VERSION/macos-arm.ini"),
                         ("macosx-x86_64", "windows-x86", "")):
    a = s.index(f"    {plat})\n")
    b = s.index(f"    {nxt})\n")
    sec = s[a:b]
    anchor = "        cd ../libaom-$AOMAV1_VERSION\n"
    if sec.count(anchor) != 1:
        sys.exit(f"aplicar-mark0: âncora do {plat} não achada")
    sec = sec.replace(anchor, f"        mark0_dav1d {cross}\n        cd $INSTALL_PATH/libaom-$AOMAV1_VERSION\n")
    old = "--enable-pthreads --enable-indev=avfoundation"
    if sec.count(old) != 1:
        sys.exit(f"aplicar-mark0: configure do {plat} não achado")
    sec = sec.replace(old, "--enable-libdav1d --enable-pthreads --enable-indev=avfoundation")
    s = s[:a] + sec + s[b:]

open(path, "w", encoding="utf-8", newline="\n").write(s)
print("aplicar-mark0: receita adaptada (FFmpeg", FFMPEG_VERSION, "· dav1d", DAV1D_VERSION, "· libvpl", VPL_VERSION, "· AMF", AMF_VERSION + ")")
