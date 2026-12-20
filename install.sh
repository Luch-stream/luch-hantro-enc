#!/bin/sh
# install.sh install|uninstall|status [KVER] -- run as root.
#
# Without DKMS: builds hantro-vpu for KVER (default: the running kernel) and
# installs it to /lib/modules/KVER/updates/luch/, which modprobe prefers over
# the kernel's own hantro_vpu. After a kernel update run "install" again (or use
# dkms.conf, which does that by itself). "uninstall" puts the stock module back.
# Either way the module is swapped at once when /dev/video* of the VPU is free,
# otherwise at the next boot.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
cmd=${1:-status}
K=${2:-$(uname -r)}
dest=/lib/modules/$K/updates/luch
ko=$dest/hantro-vpu.ko

vpu_nodes() {
	for d in /sys/class/video4linux/video*; do
		case "$(cat "$d/name" 2>/dev/null)" in *vpu*) echo "/dev/$(basename "$d")";; esac
	done
}

swap_now() {
	[ "$K" = "$(uname -r)" ] || return 0
	nodes=$(vpu_nodes)
	if [ -n "$nodes" ] && fuser $nodes >/dev/null 2>&1; then
		echo "the VPU is in use ($(fuser $nodes 2>&1 | tr -s ' ')): the module changes at the next boot"
		return 0
	fi
	if lsmod | grep -q '^hantro_vpu '; then rmmod hantro_vpu; fi
	modprobe hantro_vpu
	echo "loaded: $(cat /sys/module/hantro_vpu/version 2>/dev/null || echo stock)"
}

case "$cmd" in
install)
	make -C "$here/driver" KVER="$K" clean >/dev/null 2>&1 || true
	make -C "$here/driver" KVER="$K" KSRC="/lib/modules/$K/build"
	install -D -m644 "$here/driver/hantro-vpu.ko" "$ko"
	depmod -a "$K"
	echo "installed $ko"
	swap_now
	;;
uninstall)
	rm -f "$ko"
	rmdir "$dest" "/lib/modules/$K/updates" 2>/dev/null || true
	depmod -a "$K"
	echo "removed $ko"
	swap_now
	;;
status)
	echo "kernel $K: modprobe picks $(modinfo -k "$K" -n hantro_vpu 2>/dev/null || echo '?')"
	echo "loaded: $(cat /sys/module/hantro_vpu/version 2>/dev/null || echo 'stock (or none)')"
	;;
*)
	echo "usage: $0 install|uninstall|status [KVER]"; exit 2 ;;
esac
