CC = gcc
CFLAGS ?= -std=c89 -pedantic -Wall -Wextra -O2 -g
LDFLAGS ?=
EXE =

ifeq ($(OS),Windows_NT)
EXE = .exe
RM = del /Q
endif

OBJ = util.o bitpack.o huffman.o vorbis.o ogg.o main.o

all: optivorbis$(EXE)

optivorbis$(EXE): $(OBJ)
	$(CC) $(CFLAGS) -o $@ $(OBJ) $(LDFLAGS)

%.o: %.c ov.h
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	-$(RM) $(OBJ)
	-$(RM) optivorbis$(EXE) optivorbis
