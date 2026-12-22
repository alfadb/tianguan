#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# 拉取 Xiph Speex DSP 1.2.1 源码包到 .work/speexdsp/（上游不 vendor，按固定版本与
# sha256 固定）。只走公开 HTTPS；URL 不可用或 sha256 不匹配就停止，绝不替换成别的
# 版本。校验通过后才解压，已有解压结果只做存在性检查，不删除、不覆盖。
set -euo pipefail

ROOT=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)
SOURCE_DIR="$ROOT/.work/speexdsp"
ARCHIVE="$SOURCE_DIR/speexdsp-1.2.1.tar.gz"
SRC_DIR="$SOURCE_DIR/speexdsp-1.2.1"
URL=https://downloads.xiph.org/releases/speex/speexdsp-1.2.1.tar.gz
# 固定 sha256：2026-12-22 首次从上述 URL 下载实测所得，并与 Xiph 官方
# https://downloads.xiph.org/releases/speex/SHA256SUMS.txt 中的值一致。
SHA256=8c777343e4a6399569c72abc38a95b24db56882c83dbdb6c6424a5f4aeb54d3d

fail() { printf 'fetch-speexdsp: %s\n' "$*" >&2; exit 1; }

for tool in curl tar sha256sum; do
    command -v "$tool" >/dev/null || fail "缺少工具: $tool"
done

mkdir -p -- "$SOURCE_DIR"

if [[ -e "$ARCHIVE" || -L "$ARCHIVE" ]]; then
    printf '源码包已存在，校验 sha256: %s\n' "$ARCHIVE"
else
    tmp="$ARCHIVE.part"
    rm -f -- "$tmp"
    curl -fL --retry 2 --connect-timeout 20 -o "$tmp" "$URL" \
        || { rm -f -- "$tmp"; fail "下载失败: $URL"; }
    mv -- "$tmp" "$ARCHIVE"
fi

actual=$(sha256sum "$ARCHIVE" | cut -d' ' -f1)
[[ $actual == "$SHA256" ]] \
    || fail "sha256 不匹配: 实际 $actual，期望 $SHA256（$ARCHIVE；不替换其它版本，请人工处理后重试）"
printf 'sha256 校验通过: %s\n' "$actual"

if [[ -d "$SRC_DIR" && -f "$SRC_DIR/configure" \
    && -f "$SRC_DIR/include/speex/speex_echo.h" ]]; then
    printf '源码已解压: %s\n' "$SRC_DIR"
    exit 0
fi

if [[ -e "$SRC_DIR" || -L "$SRC_DIR" ]]; then
    fail "拒绝覆盖未知目录: $SRC_DIR（请人工处理后重试）"
fi

tar -xzf "$ARCHIVE" -C "$SOURCE_DIR" || fail "解压失败: $ARCHIVE"
[[ -f "$SRC_DIR/configure" && -f "$SRC_DIR/include/speex/speex_echo.h" ]] \
    || fail "解压结果缺少预期文件: $SRC_DIR"
printf '已解压: %s\n' "$SRC_DIR"
