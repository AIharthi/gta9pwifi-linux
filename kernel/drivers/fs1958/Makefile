obj-m += snd-soc-fs1958.o
snd-soc-fs1958-y := fs1958.o

KDIR ?= /home/aurora/.gemini/antigravity/scratch/gta9pwifi-debian/build/kernel

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) ARCH=arm64 LLVM=1 modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) ARCH=arm64 LLVM=1 clean
