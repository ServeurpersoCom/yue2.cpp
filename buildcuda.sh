#!/bin/bash

rm -rf build
mkdir build
cd build

# CUDA compiler path: NVCC env override wins, else the nvcc found on PATH,
# else the toolkit default (issue #8: distros like Arch install nvcc elsewhere)
NVCC="${NVCC:-$(command -v nvcc || echo /usr/local/cuda/bin/nvcc)}"

cmake .. -DGGML_CUDA=ON -DCMAKE_CUDA_COMPILER="$NVCC"
cmake --build . --config Release -j "$(getconf _NPROCESSORS_ONLN)"
