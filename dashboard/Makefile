CC=arm-obreey-linux-gnueabi-gcc
VERSION ?= 0
CFLAGS=-O2 -Wall -std=gnu99 -DAPP_VERSION=$(VERSION)
LDFLAGS=-linkview

dashboard.app: main.c
	$(CC) $(CFLAGS) -o dashboard.app main.c $(LDFLAGS)

clean:
	rm -f dashboard.app
