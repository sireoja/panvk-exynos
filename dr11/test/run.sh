#!/bin/sh
# Host test on a software Vulkan driver. Needs g++, glslang-tools, libvulkan-dev,
# mesa-vulkan-drivers and vulkan-validationlayers.
set -eu
cd "$(dirname "$0")"
glslangValidator -V --vn vert_spv tri.vert -o vert.h >/dev/null
glslangValidator -V --vn frag_spv col.frag -o frag.h >/dev/null
g++ -std=c++17 -shared -fPIC -fvisibility=hidden ../dr11.cpp -o libdr11.so -ldl
g++ -std=c++17 test.cpp -o test -ldl
DR11_FORCE=1 VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation ./test
