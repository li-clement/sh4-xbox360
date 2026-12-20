cmake_minimum_required(VERSION 3.20)
project(sh4-x360 LANGUAGES C)

# 用法（在 Linux/Debian 13 或 WSL 容器中构建，需先安装 xenosworks/xsdk）：
#   # CMake 固定读取源码根目录的 CMakeLists.txt，构建前可临时替换或通过子目录引入：
#   cp CMakeLists.x360.txt CMakeLists.txt   #（建议先备份原 CMakeLists.txt）
#   cmake -B build-x360 -S . \
#     -DCMAKE_TOOLCHAIN_FILE=$HOME/xsdk/cmake/xsdk.cmake \
#     -DXSDK_TOOLCHAIN=$HOME/xsdk-gcc
#   cmake --build build-x360 -j$(nproc)
#
# 构建完成后可将生成目录中的 sh4-x360.xex 拖入 macXenos（File > Open）运行测试。

file(GLOB GEN_SRCS "src/recomp/gen/*.c")
file(GLOB WIN32_SRCS "src/win32/*.c")

set(RT_SRCS
    src/runtime/rt_core.c
    src/runtime/host_x360.c
    ${WIN32_SRCS}
    src/d3d8/d3d8_x360.c
    src/game/sh4.c
    src/game/cheats.c
)

add_executable(sh4-x360 ${RT_SRCS} ${GEN_SRCS})

target_include_directories(sh4-x360 PRIVATE
    src/recomp/gen
    third_party/pl_mpeg
)

target_compile_definitions(sh4-x360 PRIVATE
    __XBOX360__=1
)

# 保留 -fwrapv 与 -fno-strict-aliasing 以确保 x86->C 静态重编译语义一致
target_compile_options(sh4-x360 PRIVATE
    -O2
    -fwrapv
    -fno-strict-aliasing
    -Wno-nonnull
)

# 生成代码体积较大，单独使用 -O1 加快编译速度并降低寄存器压力
set_source_files_properties(${GEN_SRCS} PROPERTIES
    COMPILE_OPTIONS "-O1;-fwrapv;-fno-strict-aliasing;-w"
)

target_link_libraries(sh4-x360 PRIVATE m)

if(COMMAND xsdk_add_shaders)
    xsdk_add_shaders(sh4-x360
        src/d3d8/sh4_x360.vert
        src/d3d8/sh4_x360_rigid.vert
        src/d3d8/sh4_x360.frag
    )
endif()

if(COMMAND xsdk_add_xex)
    xsdk_add_xex(sh4-x360)
endif()
