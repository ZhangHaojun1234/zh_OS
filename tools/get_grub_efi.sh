#!/usr/bin/env bash
# 准备 UEFI 引导需要的 grub x86_64-efi 模块（放进 tools/grub-efi）。
#
# 为什么需要它：build.sh 生成 EFI/efi.img 时要用 grub-mkstandalone -d <模块目录>。
# 系统里的 grub-efi-amd64-bin 常常没装，而装它要 root；这里改成
# "apt-get download 拿 .deb → dpkg-deb 解包"，全程不需要 root。
#
# 用法：
#   bash tools/get_grub_efi.sh          # 需要能访问 apt 源
# 做完再 bash build.sh，ISO 就是 BIOS + UEFI 双启动的。
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DL="$ROOT/tools/dl"
MODS="$ROOT/tools/grub-efi"

mkdir -p "$DL" "$MODS"
cd "$DL"
if ! ls grub-efi-amd64-bin_*.deb >/dev/null 2>&1; then
    echo "下载 grub-efi-amd64-bin ..."
    apt-get download grub-efi-amd64-bin
fi
DEB=$(ls -t grub-efi-amd64-bin_*.deb | head -1)
echo "解包 $DEB ..."
rm -rf "$DL/_x"
dpkg-deb -x "$DEB" "$DL/_x"
cp -rf "$DL/_x/usr/lib/grub/x86_64-efi/." "$MODS/"
rm -rf "$DL/_x"
echo "完成：$MODS 下有 $(ls "$MODS" | wc -l) 个模块文件"
