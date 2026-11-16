CC = gcc
CFLAGS = -Wall -Wextra -std=c11 -D_POSIX_C_SOURCE=200809L -I.
LIBS = -lpthread

CLIENT_BIN = client_app
SERVER_BIN = server_app

COMMON_OBJS = common/linebuf.o
CLIENT_OBJS = client/core.o client/conv.o $(COMMON_OBJS)
SERVER_OBJS = server/server.o server/match.o $(COMMON_OBJS)

CLEANFILES = $(CLIENT_BIN) $(SERVER_BIN) *.o */*.o
.PHONY: all clean

# 加入 SERVER_BIN
all: $(CLIENT_BIN) $(SERVER_BIN)

$(CLIENT_BIN): $(CLIENT_OBJS)
	$(CC) $(CFLAGS) -o $@ $(CLIENT_OBJS) $(LIBS)

$(SERVER_BIN): $(SERVER_OBJS)
	$(CC) $(CFLAGS) -o $@ $(SERVER_OBJS) $(LIBS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(CLEANFILES)
