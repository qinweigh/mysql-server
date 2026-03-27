#!/bin/bash
# MySQL 8.0 编译脚本 - 使用 4 线程
# 依赖: brew install cmake  (或从 https://cmake.org/download/ 安装)

set -e
cd "$(dirname "$0")"
BUILD_DIR="build"
mkdir -p "$BUILD_DIR"
cd "$BUILD_DIR"

echo "=== 配置 CMake ==="
cmake .. \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DDOWNLOAD_BOOST=1 \
  -DWITH_BOOST=/tmp/boost

echo "=== 编译 (4 线程) ==="
make -j4

echo "=== 编译完成 ==="
echo "mysqld 路径: $(pwd)/runtime_output_directory/mysqld"
