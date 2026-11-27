CC=arm-obreey-linux-gnueabi-gcc
CFLAGS=-O2 -Wall -std=gnu99
LDFLAGS=-linkview

clock.app: main.c
	$(CC) $(CFLAGS) -o clock.app main.c $(LDFLAGS)

clean:
	rm -f clock.app
