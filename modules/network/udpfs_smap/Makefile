IOP_BIN := udpfs_smap.irx

IOP_SRC_DIR := src/
IOP_OBJS_DIR := obj/
IOP_CFLAGS += -mno-check-zero-division
IOP_INCS := -Iinclude -Isrc
# exports.o goes first: iopfixup takes the export table's _retonly, defined after the table.
IOP_OBJS = exports.o main.o smap.o xfer.o imports.o

all:: $(IOP_BIN)

# The generated sources need obj/ before the first compile step makes it.
$(IOP_OBJS_DIR):
	mkdir -p $@
$(IOP_OBJS_DIR)build-exports.c $(IOP_OBJS_DIR)build-imports.c: | $(IOP_OBJS_DIR)

clean::
	rm -f -r $(IOP_BIN) $(IOP_OBJS_DIR)

# Every object is rebuilt when a header or this Makefile changes.
UDPFS_OBJ_DEPS := $(wildcard include/*.h) $(wildcard src/*.h) Makefile
$(addprefix $(IOP_OBJS_DIR),$(IOP_OBJS)): $(UDPFS_OBJ_DEPS)

include $(PS2SDK)/samples/Makefile.pref
include $(PS2SDK)/samples/Makefile.iopglobal
