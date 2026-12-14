#!/usr/bin/env bash
# ============================================================================
#  bash-inject 一键构建脚本
#
#  这个脚本可以在两个地方跑：
#
#   A. 直接在 Termux 里跑（推荐，最省事）
#      Termux 自带 clang/g++，产物天然就是 Android 原生 PIE，不用装任何
#      交叉工具链，也不会有 glibc/seccomp 那一类问题：
#          pkg install clang
#          BASH_ORIG=~/bash_orig ./build.sh
#
#   B. 在 x86_64 Linux 上交叉编译
#      需要 clang 与 Android NDK（可以用 NDK 的 clang 编 core.o 和 tpm）。
#
#  环境变量（都有默认值，绝大多数情况不用设）：
#    BASH_ORIG    必填，原始（未注入）的 bash 可执行文件路径
#    CC_CORE      编译 core.o 的编译器，默认自动探测
#    CCD_TPM      编译 tpm 的编译器，默认自动探测（优先级最高）
#    TARGET       --target 三元组，默认 aarch64-linux-android
#    CXX_HOST     编译注入器的 C++ 编译器，默认自动探测
#    NDK          Android NDK 根目录（仅在需要交叉编译时用）
#    OUTDIR       产物目录，默认 ./build
#
#  ---------------------------------------------------------------------------
#  关于字节一致性：
#    默认产物尺寸约 1.29MB。不同 clang 版本编译出的 .text 会有细微差别
#    （例如 clang 18 的 .text 是 0x2c20，clang 21 是 0x2b34），这属于正常
#    现象，功能完全一致，运行结果与原生 bash 相同（实测 diff 无差异）。
#    只有用同一版本 clang + 同一 TARGET 编译，才能得到逐字节相同的产物。
#
#    另一个容易踩的坑：TARGET 必须是 aarch64-linux-android 而非
#    aarch64-linux-gnu。后者会改变 clang 的默认 CPU 调度模型，连带改变
#    寄存器分配、常量池选择和内联决策（曾实测 ensure_init 差 20 字节、
#    "/dev/pts/" 从 ld.d0 变成 4 条 movk 拼装）。
#  ---------------------------------------------------------------------------
set -eu

ROOT="$(cd "$(dirname "$0")" && pwd)"
BUILD="${OUTDIR:-$ROOT/build}"
TARGET="${TARGET:-aarch64-linux-android}"

mkdir -p "$BUILD"

# --- 环境探测 -----------------------------------------------------------------
# 判断当前是否在 Termux（有 $PREFIX 且存在 $PREFIX/bin/clang）。
IN_TERMUX=0
if [ -n "${PREFIX:-}" ] && [ -x "$PREFIX/bin/clang" ]; then
    IN_TERMUX=1
fi

# 候选的 Android NDK clang 包装器。
ndk_clang() {
    [ -n "${CCD_TPM:-}" ] && { echo "$CCD_TPM"; return; }
    local roots="${NDK:-}" roots_auto
    roots_auto="/opt/android-ndk-r26d /opt/android-ndk /usr/local/lib/android/sdk/ndk/* $HOME/android-ndk-r26d"
    for r in $roots $roots_auto; do
        [ -d "$r" ] || continue
        for api in 24 21; do
            local cand
            cand=$(ls "$r"/toolchains/llvm/prebuilt/*/bin/aarch64-linux-android${api}-clang 2>/dev/null | head -1)
            [ -n "$cand" ] && { echo "$cand"; return; }
        done
    done
    echo ""
}

# --target=<triple> 形式的 clang：clang 能理解 android triple（改调度模型），
# 但它自己编 core.o（纯 -c、不需要链接 libc）没问题，编译 tpm（要链接 libc）
# 就会缺 android 头文件。所以 core.o 用它是对的。
echo "==> 环境探测"
if [ "$IN_TERMUX" = "1" ]; then
    echo "    检测到 Termux（$PREFIX），使用原生 clang"
    CC_CORE="${CC_CORE:-$PREFIX/bin/clang}"
    CCD_TPM_RESOLVED="${CCD_TPM:-$PREFIX/bin/clang}"
    CXX_HOST="${CXX_HOST:-$PREFIX/bin/g++}"
else
    CC_CORE="${CC_CORE:-clang}"
    CCD_TPM_RESOLVED=$(ndk_clang)
    if [ -z "${CXX_HOST:-}" ]; then
        for c in g++ clang++; do command -v "$c" >/dev/null 2>&1 && { CXX_HOST="$c"; break; }; done
    fi
    CXX_HOST="${CXX_HOST:-g++}"
fi
echo "    core.o : $CC_CORE ($TARGET)"
echo "    tpm    : ${CCD_TPM_RESOLVED:-<未找到>}"
echo "    binject: $CXX_HOST"

echo "==> 1/4 编译注入器（宿主平台，C++17，无第三方依赖）"
"$CXX_HOST" -std=c++17 -O2 -Wall -Wextra \
    -o "$BUILD/binject" "$ROOT/injector/binject.cpp"

echo "==> 2/4 编译注入核心（aarch64 目标文件，位置无关）"
# -fno-addrsig：不生成 .llvm_addrsig 段，保持与发布产物相同的段布局
"$CC_CORE" --target="$TARGET" -O2 -fPIC -c -fno-addrsig \
    -o "$BUILD/core.o" "$ROOT/core/core.c"

echo "==> 3/4 编译插件管理器 tpm（Android aarch64 可执行文件）"
if [ -z "$CCD_TPM_RESOLVED" ]; then
    echo "错误：找不到可用的 Android 编译器来编译 tpm。" >&2
    echo "      最简单的办法是直接在 Termux 里跑本脚本（自带 clang）。" >&2
    echo "      交叉编译的话，设置 NDK=<ndk 根目录> 或 CCD_TPM=<aarch64-linux-androidNN-clang>。" >&2
    echo "      不要用 GNU 交叉 gcc：glibc 静态产物在 Android 上会被 seccomp 拦截，" >&2
    echo "      运行时报 Unknown signal 31 (SIGSYS)。" >&2
    exit 1
fi
# Termux 原生 clang 与 NDK 包装器命令形式一致：都能直接链 Android libc。
# （Termux clang 的默认 target 就是 aarch64-unknown-linux-android24）
"$CCD_TPM_RESOLVED" -O2 -Wall -Wextra -o "$BUILD/tpm" "$ROOT/tpm/tpm.c"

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
if command -v sha256sum >/dev/null 2>&1; then
    echo "产物校验："
    sha256sum "$BUILD/bash.inj" | sed 's/^/  bash.inj /'
    sha256sum "$BUILD/tpm" | sed 's/^/  tpm      /'
    echo
    echo "参考（clang 18 + aarch64-linux-android，容器交叉编译）："
    echo "  bash.inj sha256 = 52c925dc2e0b3358662e1b7d8b6f65bce67a3a61ce96df8be732cc85e8aa3110"
    echo "参考（clang 21，Termux 原生编译）："
    echo "  bash.inj sha256 = 6d3da41e7e4e6802831319b1ab99f5231a7a0bcf6172795555e7f74cfa6131fc"
    echo "  tpm      sha256 = 0d7599a7a110a22c260a147e18ce24a7d0168b4bd53b78e6bc83a170fe97dff4"
    echo
    echo "哈希不同不等于有问题：不同 clang 版本生成的机器码有细微差别，功能等价。"
fi
