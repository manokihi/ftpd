CC ?= gcc
CPPFLAGS ?= -D_POSIX_C_SOURCE=200809L
CFLAGS ?= -Wall -Wextra -Werror -std=c11 -pedantic
LDFLAGS ?= -pthread

TARGET = ftpd
SRCS = ftpd.c
OBJS = $(SRCS:.c=.o)

DEFAULT_PORT ?= 21021
DEFAULT_HOME ?= ./ftp_home

.PHONY: all clean run

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) $(OBJS) -o $@ $(LDFLAGS)

%.o: %.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

run: $(TARGET)
	mkdir -p $(DEFAULT_HOME)
	./$(TARGET) $(DEFAULT_PORT) $(DEFAULT_HOME)

clean:
	rm -f $(OBJS) $(TARGET)