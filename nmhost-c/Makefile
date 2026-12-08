# Mister Download Manager's native messaging host, in C.
#
# Built with w64devkit's GCC (MinGW-w64). From a w64devkit shell (`make` is on its PATH):
#   make            build misterdownloadmanager-nmhost.exe
#   make debug      build debug version for WinDbg
#   make test       build and run the integration harness (needs Python on PATH)
#   make clean      remove the objects and the exe

CC := gcc
CFLAGS := -std=c11 -O2 -Wall -Wextra -Wshadow
CFLAGS_DEBUG := -std=c11 -g -O0 -Wall -Wextra -Wshadow
LDLIBS := -lws2_32 -ladvapi32 -luser32 -lshell32

EXE := misterdownloadmanager-nmhost.exe
EXE_DEBUG := misterdownloadmanager-nmhost-dbg.exe
SRCS := src/json.c src/util.c src/capture.c src/browsers.c src/ipc.c src/main.c
OBJS := $(SRCS:.c=.o)
OBJS_DEBUG := $(SRCS:.c=.dbg.o)
HDRS := src/json.h src/util.h src/capture.h src/browsers.h src/ipc.h

.PHONY: all debug clean

all: $(EXE)
debug: $(EXE_DEBUG)

$(EXE): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $(OBJS) $(LDLIBS)

$(EXE_DEBUG): $(OBJS_DEBUG)
	$(CC) $(CFLAGS_DEBUG) -o $@ $(OBJS_DEBUG) $(LDLIBS)
	
%.o: %.c $(HDRS)
	$(CC) $(CFLAGS) -c -o $@ $<

%.dbg.o: %.c $(HDRS)
	$(CC) $(CFLAGS_DEBUG) -c -o $@ $<

clean:
	rm -f $(OBJS) $(EXE)
