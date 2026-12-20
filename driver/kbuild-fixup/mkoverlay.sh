#!/bin/sh
# mkoverlay.sh KSRC OVERLAY: symlink farm of the kernel build tree with the
# files missing from ALT's headers package added (only if they are missing).
set -e
ksrc=$(readlink -f "$1"); ov=$2; here=$(dirname "$(readlink -f "$0")")
rm -rf "$ov"; mkdir -p "$ov/scripts"
for e in "$ksrc"/* "$ksrc"/.[!.]*; do
	[ -e "$e" ] || continue
	n=$(basename "$e"); [ "$n" = scripts ] && continue
	ln -sfn "$e" "$ov/$n"
done
for e in "$ksrc"/scripts/* "$ksrc"/scripts/.[!.]*; do
	[ -e "$e" ] || continue
	ln -sfn "$e" "$ov/scripts/$(basename "$e")"
done
[ -e "$ov/scripts/module-common.c" ] || cp "$here/module-common.c" "$ov/scripts/"
if [ ! -e "$ov/scripts/module.lds" ]; then
	# Preprocess module.lds.S with kbuild's own cpp_lds_S rule, as an
	# external "module" dir with no modules, against the pristine tree.
	t="$ov/.lds-build"; mkdir -p "$t"
	cp "$here/module.lds.S" "$t/"
	echo 'always-y := module.lds' > "$t/Kbuild"
	make -s -C "$ksrc" M="$t" >/dev/null
	cp "$t/module.lds" "$ov/scripts/module.lds"
fi
