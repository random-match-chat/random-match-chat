CC = gcc
CFLAGS = -Wall -Wextra -std=c11 -D_POSIX_C_SOURCE=200809L -I.
LDFLAGS =
LIBS = -lpthread

UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
	OPENSSL_PREFIX := $(shell brew --prefix openssl@3 2>/dev/null)
	ifneq ($(OPENSSL_PREFIX),)
		CFLAGS += -I$(OPENSSL_PREFIX)/include
		LDFLAGS += -L$(OPENSSL_PREFIX)/lib
	endif
endif

CLIENT_BIN = client_app
SERVER_BIN = server_app
TEST_C4_BIN = test_c4_bin

COMMON_OBJS = common/linebuf.o common/round_vote.o
CLIENT_OBJS = client/core.o client/conv.o client/round_vote_p2p.o games/game.o games/rps.o games/c4.o games/c4_board.o games/tug.o $(COMMON_OBJS)
SERVER_OBJS = server/server.o server/match.o $(COMMON_OBJS)

CLEANFILES = $(CLIENT_BIN) $(SERVER_BIN) $(TEST_C4_BIN) *.o */*.o
.PHONY: all clean test_c4

# 加入 SERVER_BIN
all: $(CLIENT_BIN) $(SERVER_BIN)

$(CLIENT_BIN): $(CLIENT_OBJS)
	$(CC) $(CFLAGS) -o $@ $(CLIENT_OBJS) $(LDFLAGS) $(LIBS) -lcrypto

$(SERVER_BIN): $(SERVER_OBJS)
	$(CC) $(CFLAGS) -o $@ $(SERVER_OBJS) $(LDFLAGS) $(LIBS)

test_c4: $(TEST_C4_BIN)
	./$(TEST_C4_BIN)

$(TEST_C4_BIN): test/test_c4.c games/c4_board.c games/c4_board.h
	$(CC) $(CFLAGS) -o $@ test/test_c4.c games/c4_board.c $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(CLEANFILES)
