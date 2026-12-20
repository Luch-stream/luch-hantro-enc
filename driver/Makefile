# Build hantro-vpu out of tree.
#
# ALT's kernel-headers-modules-pine 6.18 lacks scripts/module.lds and
# scripts/module-common.c, which Makefile.modfinal needs since 6.12. We build
# against a symlink overlay of the headers tree that adds both files. Nothing
# in the system headers is modified.
KVER    ?= $(shell uname -r)
KSRC    ?= /lib/modules/$(KVER)/build
OVERLAY := $(CURDIR)/.kdir-overlay

all: $(OVERLAY)/.stamp
	$(MAKE) -C $(OVERLAY) M=$(CURDIR) modules

$(OVERLAY)/.stamp: kbuild-fixup/mkoverlay.sh kbuild-fixup/module.lds.S kbuild-fixup/module-common.c
	sh kbuild-fixup/mkoverlay.sh $(KSRC) $(OVERLAY)
	touch $@

clean:
	-$(MAKE) -C $(OVERLAY) M=$(CURDIR) clean
	rm -rf $(OVERLAY)

.PHONY: all clean
