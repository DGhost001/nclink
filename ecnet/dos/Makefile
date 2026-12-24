# ECNET for DOS: Open Watcom and nasm.   make WATCOM=/opt/owc
WATCOM ?= /opt/owc
export WATCOM
export INCLUDE := $(WATCOM)/h
BIN    := $(WATCOM)/binl
CFLAGS := -zq -0 -ms -os -s -wx -we

all: ECNET.EXE ECTEST.EXE ECDTEST.EXE

ECNET.EXE: ecnet.lnk ecres.o ecask.o eclink.o ecredir.o ecnet.o i_modem.o
	$(BIN)/wlink lib $(WATCOM)/lib286/dos/clibs @$<

ECTEST.EXE: ectest.o ecmodem.o eclink.o ecask.o
	$(BIN)/wlink option quiet option map=ectest.map system dos option stack=2k name $@ $(addprefix file ,$^)

ECDTEST.EXE: ecdtest.o
	$(BIN)/wlink option quiet option map=ecdtest.map system dos option stack=4k name $@ file $<

%.o: %.c eclink.h ecredir.h ecnet.h
	$(BIN)/wcc $(CFLAGS) -fo=$@ $<
%.o: %.asm
	nasm -f obj -o $@ $<
# only there while loading
ecnet.o: ecnet.c eclink.h ecredir.h ecnet.h omfinit.py
	$(BIN)/wcc $(CFLAGS) -zl -dINIT -fo=$@ $<
	python3 omfinit.py $@
i_modem.o: ecmodem.c eclink.h omfinit.py
	$(BIN)/wcc $(CFLAGS) -zl -dINIT -fo=$@ $<
	python3 omfinit.py $@
clean:
	rm -f *.o *.map *.err *.EXE
.PHONY: all clean
