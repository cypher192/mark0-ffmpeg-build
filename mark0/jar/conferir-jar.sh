#!/bin/bash
# Monta o JAR livre de uma plataforma e o abre pelo Java. Uso: conferir-jar.sh <plataforma> <pasta das bibliotecas>
set -eu
p=$1; libs=$2; aqui=$(cd "$(dirname "$0")" && pwd); M=https://repo1.maven.org/maven2/org/bytedeco
mkdir -p "$aqui/t"; cd "$aqui/t"
baixa() { [ -s "$1" ] || curl -fsSLO --retry 5 "$M/$2/$1"; }
baixa javacpp-1.5.14.jar javacpp/1.5.14; baixa javacpp-1.5.14-$p.jar javacpp/1.5.14; baixa javacv-1.5.14.jar javacv/1.5.14
baixa ffmpeg-8.1.2-1.5.14.jar ffmpeg/8.1.2-1.5.14; baixa ffmpeg-8.1.2-1.5.14-$p-gpl.jar ffmpeg/8.1.2-1.5.14
python3 ../../reempacotar.py ffmpeg-8.1.2-1.5.14-$p-gpl.jar "$libs" livre.jar mark0.2-livre
java -Dorg.bytedeco.javacpp.cachedir="$PWD/cache" -cp "javacpp-1.5.14.jar:javacpp-1.5.14-$p.jar:javacv-1.5.14.jar:ffmpeg-8.1.2-1.5.14.jar:livre.jar" ../ConfereJar.java ../../amostras
