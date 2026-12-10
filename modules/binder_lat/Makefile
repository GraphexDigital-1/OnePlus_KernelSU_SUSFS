obj-m := binder_lat.o

# KDIR = arbol del kernel YA compilado (con .config y Module.symvers del kernel flasheado)
KDIR ?= $(HOME)/op10p-kernel/kernel-op-10-pro
# en CI lo compila .github/actions/build-kernel (bloque "Modulos propios")

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) ARCH=arm64 LLVM=1 modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
