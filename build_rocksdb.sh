#!/bin/bash
set -e

# 1. 创建一个独立的构建目录（无论里面多乱，删了这个目录就能彻底重置）
mkdir -p build
cd build

# 2. 运行 CMake 固化配置（通过 -D 传递参数）
echo "正在生成 CMake 配置..."
cmake .. \
  -DCMAKE_BUILD_TYPE=Release \
  -DWITH_TCMALLOC=ON \
  -DWITH_SNAPPY=ON \
  -DWITH_ZSTD=ON \
  -DWITH_GFLAGS=ON \
  -DWITH_TESTS=OFF \
  -DROCKSDB_BUILD_SHARED=OFF

# 3. 开始编译
echo "开始 48 核极速编译..."
make -j48

echo "编译完成！库文件在 build 目录下。"