# q706f gfharness (protocol profile 2). Native build on the tablet:
#   make TEE_INC=<dir containing linux/tee.h>   (the 7.3.4-fp uapi headers)
# Cross build on the PC, inside scripts/dev-shell.sh:
#   make CC=aarch64-linux-gnu-gcc TEE_INC=/work/sources/linux-fp/include/uapi
CC ?= cc
TEE_INC ?=
CFLAGS ?= -O2 -Wall -Wextra -Wno-unused-parameter
CPPFLAGS += -DGF_PROFILE=2 $(if $(TEE_INC),-I$(TEE_INC))

gfharness: gfharness.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $<

clean:
	rm -f gfharness

.PHONY: clean
