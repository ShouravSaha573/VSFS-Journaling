CC=gcc
CFLAGS=-D_GNU_SOURCE -Wall -Wextra -O2 -std=c11

all: mkfs validator journal

mkfs: mkfs.c
	$(CC) $(CFLAGS) -o mkfs mkfs.c

validator: validator.c
	$(CC) $(CFLAGS) -o validator validator.c

journal: journal.c
	$(CC) $(CFLAGS) -o journal journal.c

fresh:
	./mkfs
	cp vsfs.img vsfs.clean.img
	./validator

test:
	cp vsfs.clean.img vsfs.img
	./journal create a
	./journal create b
	./validator
	./journal install
	./validator

clean:
	rm -f mkfs validator journal *.o vsfs.clean.img
