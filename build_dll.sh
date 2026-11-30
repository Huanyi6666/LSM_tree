#!/bin/bash
# build_dll.sh — 编译 LSM-Tree 引擎为 DLL（零运行时依赖）
# 用法: bash build_dll.sh

set -e

cd "$(dirname "$0")/engine"

echo "=== Building LSM Engine DLL ==="

# 优先使用项目机器上的 MinGW；换机器时回退到 PATH 里的 g++。
GXX="D:/Tool/mingw64/bin/g++.exe"
if [ ! -x "$GXX" ]; then
    GXX="g++"
fi

# -static: 静态链接所有库（libstdc++, libgcc, libwinpthread）
#   生成的 DLL 不依赖 MinGW 运行时 DLL，Python 可直接加载
# -shared: 生成 DLL 而非 exe
"$GXX" -shared -static -static-libgcc -static-libstdc++ \
    -std=c++17 -Wall -Wextra -O2 -g \
    -I include \
    -DLSM_EXPORT \
    -o lsm_engine.dll \
    src/wal.cpp \
    src/memtable.cpp \
    src/block_cache.cpp \
    src/sstable.cpp \
    src/lsm_tree.cpp \
    src/lsm_api.cpp

echo "Done: lsm_engine.dll"
