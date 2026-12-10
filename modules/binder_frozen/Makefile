obj-m := binder_frozen.o

# en CI lo compila .github/actions/build-kernel (bloque "Modulos propios")
KDIR ?= $(HOME)/op10p-kernel/kernel-op-10-pro

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) ARCH=arm64 LLVM=1 modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
