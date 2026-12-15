IOP_BIN  = raudp_ms.irx
IOP_OBJS = raudp.o imports.o exports.o

IOP_CFLAGS += -DRA_MINISTACK
ifneq ($(RA_AGENT_VERSION),)
IOP_CFLAGS += -DRA_AGENT_VERSION=\"$(RA_AGENT_VERSION)\"
endif
IOP_INCS += -I. -I../common -I../../iopcore/common -I../udpfs_smap/include -I../udpfs_ministack/include

include $(PS2SDK)/Defs.make
include ../../Rules.bin.make
include $(PS2SDK)/samples/Makefile.iopglobal
