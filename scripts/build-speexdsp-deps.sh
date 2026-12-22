#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# 为天关录屏的软件回声消除构建 Xiph Speex DSP 1.2.1 静态库：
#   ohos: 用 OHOS SDK 工具链交叉编译 AArch64 静态 PIC 归档到 .work/speexdsp-ohos；
#   host: 用宿主编译器编译静态归档到 .work/speexdsp-host，供宿主单测链接。
# 用法: scripts/build-speexdsp-deps.sh ohos [jobs: 1..4]
#       scripts/build-speexdsp-deps.sh host [jobs: 1..4]
# 上游 1.2.1 源码包只带 autotools configure（没有 CMakeLists.txt），这里用其自带的
# configure 构建，关闭共享库与示例程序；不修改上游源码，不开启 FIXED_POINT，只保留
# 浮点实现。安装前缀只放头文件与 libspeexdsp.a。
set -euo pipefail
export LC_ALL=C
mode=${1:-}
jobs=${2:-4}
case "$mode" in
  ohos|host) ;;
  *) echo "Usage: $0 ohos [jobs: 1..4] | $0 host [jobs: 1..4]" >&2; exit 2 ;;
esac
[[ $# -le 2 && $jobs =~ ^[1-4]$ ]] || { echo 'jobs must be 1..4' >&2; exit 2; }

repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)
src="$repo/.work/speexdsp/speexdsp-1.2.1"
root="$repo/.work/speexdsp-build"
build="$root/$mode"
prefix="$repo/.work/speexdsp-$mode"

for tool in make install; do
  command -v "$tool" >/dev/null || { echo "Missing existing tool: $tool" >&2; exit 1; }
done

# 源码由 scripts/fetch-speexdsp.sh 解压并校验，缺失就停止，不自动下载。
for file in "$src/configure" "$src/include/speex/speex_echo.h" \
  "$src/include/speex/speexdsp_types.h" "$src/libspeexdsp/mdf.c"; do
  test -f "$file" || {
    echo "Missing Speex DSP source file: $file (run scripts/fetch-speexdsp.sh first)" >&2
    exit 1
  }
done

# 构建目录与安装前缀都是本脚本自己的输出：每次从头构建，避免旧归档残留。删除前
# 按显式白名单核对路径。
reset_owned_dir() {
  local dir=$1
  case $dir in
    "$root/ohos"|"$root/host"|"$repo/.work/speexdsp-ohos"|"$repo/.work/speexdsp-host") ;;
    *) echo "Refusing to delete unexpected path: $dir" >&2; exit 1 ;;
  esac
  rm -rf -- "$dir"
}
reset_owned_dir "$build"
reset_owned_dir "$prefix"
mkdir -p "$build" "$prefix"
exec > >(tee "$build/run.log") 2>&1
trap 'rc=$?; if ((rc)); then echo "FAILED exit=$rc mode=$mode; log=$build/run.log" >&2; fi' EXIT
printf 'MODE=%s\nBUILD=%s\nPREFIX=%s\n' "$mode" "$build" "$prefix"

fail() { echo "$*" >&2; exit 1; }
tail_log() { tail -40 "$1" >&2; }

# configure/make 子进程里鸿蒙工具链目录排在 /usr/bin 前面；该目录的 diff 在文件
# 不存在时返回 0，会让 config.status 误判 config.h 未变化而不落盘。把系统工具
# 目录放到最前，避免调用 SDK 的同名工具。
run_path="/usr/local/bin:/usr/bin:/bin:$PATH"

if [[ $mode == ohos ]]; then
  # 固定 OHOS SDK（与仓库其它脚本相同的 26.0.0.821 SDK）。
  sdk=/home/worker/harmonyos/command-line-tools/26.0.0.821/sdk/default/openharmony
  native="$sdk/native"
  sysroot="$native/sysroot"
  test -f "$native/oh-uni-package.json" || fail "Missing OHOS SDK: $native"
  grep -Eq '"apiVersion": "26"' "$native/oh-uni-package.json"
  grep -Eq '"version": "26.0.0.105"' "$native/oh-uni-package.json"
  llvm_cc="$native/llvm/bin/clang"
  llvm_ar="$native/llvm/bin/llvm-ar"
  llvm_ranlib="$native/llvm/bin/llvm-ranlib"
  llvm_nm="$native/llvm/bin/llvm-nm"
  llvm_readelf="$native/llvm/bin/llvm-readelf"
  llvm_strip="$native/llvm/bin/llvm-strip"
  for tool in "$llvm_cc" "$llvm_ar" "$llvm_ranlib" "$llvm_nm" "$llvm_readelf" \
    "$llvm_strip" "$sysroot/usr/include/sys/socket.h" \
    "$sysroot/usr/lib/aarch64-linux-ohos/libc.so"; do
    test -e "$tool" || fail "Missing OHOS SDK file: $tool"
  done

  # 编译器包装：目标与 sysroot 放在 wrapper 里，configure 的编译/链接探测和正式
  # 编译都走同一组 OHOS clang 参数。
  toolchain="$build/toolchain"
  mkdir -p "$toolchain"
  cat > "$toolchain/ohos-cc" <<EOF
#!/bin/sh
exec '$llvm_cc' --target=aarch64-linux-ohos --sysroot='$sysroot' "\$@"
EOF
  chmod +x "$toolchain/ohos-cc"
  "$toolchain/ohos-cc" -dM -E -x c /dev/null > "$build/predefined-macros.txt"
  grep -q '__aarch64__' "$build/predefined-macros.txt"
  grep -q '__OHOS__' "$build/predefined-macros.txt"

  cc="$toolchain/ohos-cc"
  ar="$llvm_ar"
  ranlib="$llvm_ranlib"
  strip="$llvm_strip"
  nm_tool="$llvm_nm"
  cflags='-O2 -fPIC'
  # 源码包自带的 config.sub（2022 年）不识别 ohos，host 用 aarch64-linux-gnu 让
  # configure 进入交叉编译模式；真正目标仍由 CC wrapper 的 --target=aarch64-linux-ohos
  # 决定（__aarch64__ 与 __OHOS__ 宏已在上面验证）。
  build_triple=$(PATH="$run_path" "$src/config.guess")
  configure_args=(
    --prefix="$prefix"
    --host=aarch64-linux-gnu --build="$build_triple"
    --disable-shared --enable-static --disable-examples
  )
else
  for tool in cc ar ranlib nm; do
    command -v "$tool" >/dev/null || fail "Missing existing tool: $tool"
  done
  cc=$(command -v cc)
  ar=$(command -v ar)
  ranlib=$(command -v ranlib)
  strip=$(command -v strip)
  nm_tool=$(command -v nm)
  cflags='-O2'
  configure_args=(
    --prefix="$prefix"
    --disable-shared --enable-static --disable-examples
  )
fi

printf '\nConfigure Speex DSP %s (static, no examples, floating point)\n' "$mode"
(
  cd "$build"
  export PATH="$run_path"
  export CC="$cc" CFLAGS="$cflags" AR="$ar" RANLIB="$ranlib" STRIP="$strip" NM="$nm_tool"
  "$src/configure" "${configure_args[@]}"
) > "$build/configure.log" 2>&1 || {
  echo "Speex DSP configure failed; see $build/configure.log" >&2
  tail_log "$build/configure.log"
  exit 1
}
# 浮点实现：configure 默认定义 FLOATING_POINT；脚本不传 --enable-fixed-point。
if grep -q '^#define FIXED_POINT' "$build/config.h"; then
  fail 'FIXED_POINT was unexpectedly enabled'
fi
grep -q '^#define FLOATING_POINT' "$build/config.h" || fail 'FLOATING_POINT is not enabled'

printf '\nBuild Speex DSP %s\n' "$mode"
(
  cd "$build"
  export PATH="$run_path"
  make -j"$jobs"
) > "$build/build.log" 2>&1 || {
  echo 'Speex DSP build failed' >&2
  tail_log "$build/build.log"
  exit 1
}

archive="$build/libspeexdsp/.libs/libspeexdsp.a"
[[ -s $archive ]] || fail "missing build output: $archive"
mkdir -p "$prefix/lib" "$prefix/include/speex"
install -m 644 "$archive" "$prefix/lib/libspeexdsp.a"
for header in speex_echo.h speex_jitter.h speex_preprocess.h speex_resampler.h \
  speexdsp_types.h; do
  install -m 644 "$src/include/speex/$header" "$prefix/include/speex/$header"
done
install -m 644 "$build/include/speex/speexdsp_config_types.h" \
  "$prefix/include/speex/speexdsp_config_types.h"

# 校验：OHOS 用 SDK llvm-readelf 确认每个归档成员都是 AArch64 ELF64，用 llvm-nm
# 确认回声消除符号已定义；host 用系统 nm 确认同一组符号。前缀里不得有共享库。
evidence="$build/evidence"
mkdir -p "$evidence"
printf '\nValidation\n'
lib="$prefix/lib/libspeexdsp.a"
[[ -s $lib ]] || fail "Missing static library: $lib"
if [[ $mode == ohos ]]; then
  "$ar" t "$lib" > "$evidence/libspeexdsp.members.txt" || fail "llvm-ar t failed on $lib"
  members=$(wc -l < "$evidence/libspeexdsp.members.txt")
  ((members > 0)) || fail 'libspeexdsp.a has no archive members'
  "$llvm_readelf" -h "$lib" > "$evidence/libspeexdsp.elf.txt" 2>/dev/null || \
    fail "llvm-readelf failed on $lib (not an ELF archive?)"
  bad_machine=$(grep 'Machine:' "$evidence/libspeexdsp.elf.txt" | grep -vc 'AArch64' || true)
  bad_class=$(grep 'Class:' "$evidence/libspeexdsp.elf.txt" | grep -vc 'ELF64' || true)
  machines=$(grep -c 'Machine:' "$evidence/libspeexdsp.elf.txt" || true)
  ((machines == members && bad_machine == 0 && bad_class == 0)) || \
    fail "libspeexdsp.a has non-AArch64/ELF64 members (members=$members headers=$machines bad_machine=$bad_machine bad_class=$bad_class)"
  first=$(head -n 1 "$evidence/libspeexdsp.members.txt")
  "$ar" p "$lib" "$first" > "$evidence/libspeexdsp.first.o" || \
    fail "cannot extract $first from $lib"
  "$llvm_readelf" -h "$evidence/libspeexdsp.first.o" > "$evidence/libspeexdsp.first.elf.txt"
  class=$(sed -n 's/^ *Class: *//p' "$evidence/libspeexdsp.first.elf.txt" | head -n 1)
  machine=$(sed -n 's/^ *Machine: *//p' "$evidence/libspeexdsp.first.elf.txt" | head -n 1)
  printf '  %-18s %4d members  first=%-20s %s, %s\n' \
    'libspeexdsp.a' "$members" "$first" "$class" "$machine"
  grep -E '^( *Class:| *Machine:)' "$evidence/libspeexdsp.first.elf.txt" | sed 's/^/      /'
  "$nm_tool" --defined-only "$lib" > "$evidence/libspeexdsp.symbols.txt"
else
  "$nm_tool" --defined-only "$lib" > "$evidence/libspeexdsp.symbols.txt"
  printf '  %-18s host nm symbols: %s\n' 'libspeexdsp.a' "$evidence/libspeexdsp.symbols.txt"
fi
for symbol in speex_echo_state_init speex_echo_cancellation; do
  hit=$(grep -E "[[:space:]]T $symbol$" "$evidence/libspeexdsp.symbols.txt" | head -n 1 || true)
  [[ -n $hit ]] || fail "libspeexdsp.a does not define $symbol"
  printf '  %-18s %s\n' 'libspeexdsp.a' "$hit"
done

for header in speexdsp_types.h speexdsp_config_types.h speex_echo.h \
  speex_preprocess.h speex_resampler.h speex_jitter.h; do
  [[ -s $prefix/include/speex/$header ]] || fail "missing installed header: $prefix/include/speex/$header"
done
printf '  headers: %s/include/speex/{speexdsp_types,speexdsp_config_types,speex_echo,speex_preprocess,speex_resampler,speex_jitter}.h\n' "$prefix"

if find "$prefix" -type f \( -name '*.so' -o -name '*.so.*' -o -name '*.dylib' \) | grep -q .; then
  fail 'Unexpected shared object installed in the static prefix'
fi

printf '\nSUCCESS mode=%s\nPREFIX=%s\nBUILD_LOG=%s/run.log\n' "$mode" "$prefix" "$build"
