#!/usr/bin/env bash
# ============================================================================
#  bash-inject 一键构建脚本
#
#  依赖：
#    - 宿主 C++17 编译器（默认 g++），用于编译注入器
#    - clang（用于 aarch64 交叉编译），或任何 aarch64-linux-gnu-gcc
#    - 可选：aarch64 静态 libc（编译 tpm 用）
#
#  环境变量：
#    BASH_ORIG    必填，原始（未注入）的 bash 可执行文件路径
#    CC_CORE      编译 core.o 的 aarch64 clang，默认 clang
#    TARGET       --target 三元组，默认 aarch64-linux-android（重要，见下）
#    CC_TPM       编译 tpm 的交叉 gcc，默认 aarch64-linux-gnu-gcc
#    CXX_HOST     宿主 C++ 编译器，默认 g++
#    OUTDIR       产物目录，默认 ./build
#
#  重要：TARGET 必须是 aarch64-linux-android。
#  该三元组会影响 clang 的默认 CPU 调度模型，进而改变生成的机器码。
#  若改成 aarch64-linux-gnu，core.o 仍可编译且功能正常，但生成的
#  .text 与发布版不同（相差 20 字节），注入后的 bash 也就不是同一份字节。
#  需要与发布产物逐字节一致时，请保持 TARGET 不变、并保留 -fno-addrsig。
# ============================================================================
set -eu

ROOT="$(cd "$(dirname "$0")" && pwd)"
BUILD="${OUTDIR:-$ROOT/build}"
CC_CORE="${CC_CORE:-clang}"
TARGET="${TARGET:-aarch64-linux-android}"
CC_TPM="${CC_TPM:-aarch64-linux-gnu-gcc}"
CXX_HOST="${CXX_HOST:-g++}"

mkdir -p "$BUILD"

echo "==> 1/4 编译注入器（宿主平台，C++17，无第三方依赖）"
"$CXX_HOST" -std=c++17 -O2 -Wall -Wextra \
    -o "$BUILD/binject" "$ROOT/injector/binject.cpp"

echo "==> 2/4 编译注入核心（aarch64 目标文件，位置无关）"
# -fno-addrsig：不生成 .llvm_addrsig 段，保持与发布产物相同的段布局
"$CC_CORE" --target="$TARGET" -O2 -fPIC -c -fno-addrsig \
    -o "$BUILD/core.o" "$ROOT/core/core.c"

echo "==> 3/4 编译插件管理器 tpm（aarch64 可执行文件）"
# 若交叉环境没有 aarch64 静态 libc，可去掉 -static 改为动态链接
"$CC_TPM" -O2 -Wall -Wextra -static \
    -o "$BUILD/tpm" "$ROOT/tpm/tpm.c"

echo "==> 4/4 生成注入版 bash"
"$BUILD/binject" \
    "${BASH_ORIG:?请用 BASH_ORIG 指定原始 bash 文件路径}" \
    "$BUILD/core.o" \
    "$BUILD/bash.inj" \
    "$ROOT/core/meta"

echo
echo "完成。产物在 $BUILD/"
echo "  binject    注入器（宿主可执行）"
echo "  core.o     注入核心（aarch64 目标文件）"
echo "  tpm        插件管理器（aarch64 可执行）"
echo "  bash.inj   已注入的 bash"
echo
echo "校验（默认核心，clang + aarch64-linux-android）："
echo "  sha256 = 52c925dc2e0b3358662e1b7d8b6f65bce67a3a61ce96df8be732cc85e8aa3110"
echo "  size   = 1297168"