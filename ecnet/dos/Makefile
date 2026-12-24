# ECNET for DOS: Open Watcom and nasm.   make WATCOM=/opt/owc
# make TINY=1 in a copy of this folder: a cache of 64 pages and 8 files, for tests
WATCOM ?= /opt/owc
export WATCOM
export INCLUDE := $(WATCOM)/h
BIN    := $(WATCOM)/binl
CFLAGS := -zq -0 -ms -os -s -wx -we $(TINY:%=-dPAGES=64 -dFILES=8)

all: ECNET.EXE ECTEST.EXE ECDTEST.EXE ECWTEST.EXE ECATEST.EXE

ECNET.EXE: ecnet.lnk ecres.o ecask.o eclink.o ecredir.o ecwrite.o eccache.o ecnet.o i_cache.o i_modem.o
	$(BIN)/wlink lib $(WATCOM)/lib286/dos/clibs @$<

ECTEST.EXE: ectest.o ecmodem.o eclink.o ecask.o
	$(BIN)/wlink option quiet option map=ectest.map system dos option stack=2k name $@ $(addprefix file ,$^)

ECDTEST.EXE: ecdtest.o
ECWTEST.EXE: ecwtest.o
ECATEST.EXE: ecatest.o
ECDTEST.EXE ECWTEST.EXE ECATEST.EXE:
	$(BIN)/wlink option quiet option map=$(<:.o=.map) system dos option stack=4k name $@ file $<

%.o: %.c eclink.h ecredir.h ecnet.h eccache.h ecfile.h ectests.h
	$(BIN)/wcc $(CFLAGS) -fo=$@ $<
%.o: %.asm
	nasm -f obj $(TINY:%=-DPAGES=64 -DFILES=8) -o $@ $<
# only there while loading
ecnet.o i_cache.o: %.o: %.c eclink.h ecredir.h ecnet.h eccache.h ecfile.h omfinit.py
	$(BIN)/wcc $(CFLAGS) -zl -dINIT -fo=$@ $<
	python3 omfinit.py $@
i_modem.o: ecmodem.c eclink.h omfinit.py
	$(BIN)/wcc $(CFLAGS) -zl -dINIT -fo=$@ $<
	python3 omfinit.py $@
clean:
	rm -f *.o *.map *.err *.EXE
.PHONY: all clean
