CC=gcc
CFLAGS=-O2 -Wall -Wextra
LDFLAGS=-liec61850 -lpthread

TARGET=collector_bot
SRC=src/collector_bot.c

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

clean:
	rm -f $(TARGET)

.PHONY: all clean
