#!/bin/sh
# Check that /lib/modules/$K/updates/dkms wins over kernel/ for hantro_vpu,
# then undo everything. Run as root.
set -e
here=$(cd "$(dirname "$0")" && pwd)
K=$(uname -r); M=/lib/modules/$K; B=/root/luch-modules-backup-$K
mkdir -p $B; cp -a $M/modules.* $B/
echo "before: $(modinfo -n hantro_vpu)"
install -D -m644 "$here/../driver/hantro-vpu.ko" $M/updates/dkms/hantro-vpu.ko
depmod -a $K
echo "with updates/: $(modinfo -n hantro_vpu)"
grep -E '^(updates|kernel)/.*hantro' $M/modules.dep | cut -d: -f1
sh "$here/swap.sh" stock | head -1   # modprobe now picks updates/
# undo
rm -f $M/updates/dkms/hantro-vpu.ko; rmdir $M/updates/dkms $M/updates 2>/dev/null || true
depmod -a $K
echo "after undo: $(modinfo -n hantro_vpu)"
for f in $B/modules.*; do cmp -s $f $M/$(basename $f) || echo "differs after undo: $(basename $f)"; done
sh "$here/swap.sh" stock | head -1
ls -d $M/updates 2>/dev/null || echo "updates/ removed"
