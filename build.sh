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
#    NDK           Android NDK 根目录（编译 tpm 用），默认 /opt/android-ndk-r26d
#    CCD_TPM      Android NDK 里的 clang 包装器绝对路径，优先级高于 NDK
#    CC_CORE      编译 core.o 的 aarch64 clang，默认 clang
#    TARGET       --target 三元组，默认 aarch64-linux-android（重要，见下）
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
NDK="${NDK:-/opt/android-ndk-r26d}"
CXX_HOST="${CXX_HOST:-g++}"

# --- 定位 NDK 里的 Android clang 包装器（编译 tpm 用）------------------------
# 为什么必须用 NDK 而不是 GNU 交叉 gcc：
#   GNU 静态 glibc 产物在 Android 上会触发 seccomp 拦截，运行时报
#   "Unknown signal 31"(SIGSYS) 直接崩。tpm 是跑在 Termux 里的 Android
#   原生进程，必须链 /system/bin/linker64。NDK r26d 的 android24 包装器
#   生成的正是这种 PIE 动态可执行文件，与发布版同构。
find_ndk_cc() {
    [ -n "${CCD_TPM:-}" ] && { echo "$CCD_TPM"; return; }
    local api
    for api in 24 21; do
        local cand
        cand=$(ls "$NDK"/toolchains/llvm/prebuilt/*/bin/aarch64-linux-android${api}-clang 2>/dev/null | head -1)
        [ -n "$cand" ] && { echo "$cand"; return; }
    done
    echo ""
}
CCD_TPM_RESOLVED=$(find_ndk_cc)

mkdir -p "$BUILD"

echo "==> 1/4 编译注入器（宿主平台，C++17，无第三方依赖）"
"$CXX_HOST" -std=c++17 -O2 -Wall -Wextra \
    -o "$BUILD/binject" "$ROOT/injector/binject.cpp"

echo "==> 2/4 编译注入核心（aarch64 目标文件，位置无关）"
# -fno-addrsig：不生成 .llvm_addrsig 段，保持与发布产物相同的段布局
"$CC_CORE" --target="$TARGET" -O2 -fPIC -c -fno-addrsig \
    -o "$BUILD/core.o" "$ROOT/core/core.c"

echo "==> 3/4 编译插件管理器 tpm（Android aarch64 可执行文件）"
if [ -z "$CCD_TPM_RESOLVED" ]; then
    echo "错误：找不到 Android NDK 的 aarch64 clang。" >&2
    echo "      请设置 NDK=<ndk 根目录> 或 CCD_TPM=<aarch64-linux-androidNN-clang 全路径>。" >&2
    echo "      注意不要用 GNU 交叉 gcc 编译 tpm：glibc 静态产物在 Android 上会" >&2
    echo "      被 seccomp 拦截，运行时报 Unknown signal 31。" >&2
    exit 1
fi
echo "    使用 $CCD_TPM_RESOLVED"
"$CCD_TPM_RESOLVED" -O2 -Wall -Wextra \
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