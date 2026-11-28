CC=arm-obreey-linux-gnueabi-gcc
CFLAGS=-O2 -Wall -std=gnu99
LDFLAGS=-linkview

notes.app: main.c
	$(CC) $(CFLAGS) -o notes.app main.c $(LDFLAGS)

clean:
	rm -f notes.app
