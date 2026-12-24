# ECNET for DOS: Open Watcom and nasm.   make WATCOM=/opt/owc
WATCOM ?= /opt/owc
export WATCOM
export INCLUDE := $(WATCOM)/h
BIN    := $(WATCOM)/binl
CFLAGS := -zq -0 -ms -os -s -wx -we

ECTEST.EXE: ectest.o ecmodem.o eclink.o ecask.o
	$(BIN)/wlink option quiet option map=ectest.map system dos option stack=2k name $@ $(addprefix file ,$^)

%.o: %.c eclink.h
	$(BIN)/wcc $(CFLAGS) -fo=$@ $<
ecask.o: ecask.asm
	nasm -f obj -o $@ $<
clean:
	rm -f *.o *.map *.err *.EXE
.PHONY: clean
