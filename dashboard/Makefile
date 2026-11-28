CC=arm-obreey-linux-gnueabi-gcc
CFLAGS=-O2 -Wall -std=gnu99
LDFLAGS=-linkview

dashboard.app: main.c
	$(CC) $(CFLAGS) -o dashboard.app main.c $(LDFLAGS)

clean:
	rm -f dashboard.app
