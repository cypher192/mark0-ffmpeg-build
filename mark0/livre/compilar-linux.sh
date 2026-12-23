#!/bin/bash
# Castelo de Cobertas, versão livre: compila só as bibliotecas do FFmpeg para o Linux (x86_64 ou arm64, a da máquina), sem os
# codecs proprietários e com os decodificadores que chamam o GStreamer. As JNI são as do JAR da bytedeco (reempacotar.py).
# Rodar como root num Ubuntu 22.04 (WSL ou GitHub), dentro de uma cópia do fork mark0-ffmpeg-build.
# Uso: bash mark0/livre/compilar-linux.sh <pasta de saída> [--lgpl]   (--lgpl: sem --enable-gpl)
set -eu
saida=$1; lgpl=${2:-}
aqui=$(cd "$(dirname "$0")/../.." && pwd)
case $(uname -m) in x86_64) plataforma=linux-x86_64;; aarch64) plataforma=linux-arm64;; *) echo "arquitetura não prevista"; exit 1;; esac
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq build-essential pkgconf git file wget curl zstd unzip tar bzip2 gzip xz-utils patch autoconf-archive autogen automake \
    make ninja-build libtool bison flex perl nasm ragel gperf python3 python3-pip libssl-dev zlib1g-dev libbz2-dev libva-dev libdrm-dev \
    libasound2-dev libxcb1-dev libxcb-shm0-dev libxcb-glx0-dev libpulse-dev libudev-dev libfontconfig-dev > /tmp/apt-livre.log 2>&1 \
    || { tail -20 /tmp/apt-livre.log; exit 1; }
# As mesmas dependências do FFmpeg da bytedeco: com estes dois, o libavdevice passaria a pedir libxcb-shape e libxcb-xfixes,
# que nem todo Linux tem (e o app não abriria o FFmpeg).
apt-get remove -y -qq libxcb-shape0-dev libxcb-xfixes0-dev > /dev/null 2>&1 || true
python3 -m pip install -q "cmake>=3.31,<4" meson
hash -r
cd "$aqui"
mkdir -p ferramentas && cd ferramentas
if [ ! -f /usr/local/include/vulkan/vulkan.h ]; then
    curl -fLO --retry 5 https://sdk.lunarg.com/sdk/download/1.4.313.0/linux/vulkansdk-linux-x86_64-1.4.313.0.tar.xz
    tar -xf vulkansdk-linux-x86_64-1.4.313.0.tar.xz
    cp -a 1.4.313.0/x86_64/* /usr/local/
fi
if [ $plataforma = linux-arm64 ]; then
    [ -d userland-master ] || curl -fL --retry 5 https://github.com/raspberrypi/userland/archive/master.tar.gz | tar -xz
    (cd userland-master && bash buildme --aarch64)
    export USERLAND_PATH=$PWD/userland-master/
fi
cd "$aqui"
git checkout -q -- ffmpeg/cppbuild.sh
python3 mark0/livre/receita-livre.py ffmpeg/cppbuild.sh $lgpl
export MAKEJ=${MAKEJ:-$(nproc)}
bash cppbuild.sh -platform $plataforma -extension -gpl install ffmpeg
cd ffmpeg/cppbuild/$plataforma-gpl
mkdir -p "$saida"
cp -L lib/lib{avcodec,avdevice,avfilter,avformat,avutil,swresample,swscale}.so.[0-9]* bin/ffmpeg bin/ffprobe "$saida"/
if readelf -d "$saida"/libavdevice.so.62 | grep -E "libxcb-(shape|xfixes)"; then echo "libavdevice com dependência nova"; exit 1; fi
if [ "$lgpl" = --lgpl ]; then "$saida"/ffmpeg -hide_banner -L | head -1 | grep -q "Lesser General Public License" || { echo "não saiu LGPL"; exit 1; }; fi
echo COMPILOU $plataforma
