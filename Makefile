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
<<<<<<< HEAD
TEST_C4_BIN = test_c4_bin

COMMON_OBJS = common/linebuf.o
CLIENT_OBJS = client/core.o client/conv.o games/game.o games/c4.o games/c4_board.o $(COMMON_OBJS)
SERVER_OBJS = server/server.o server/match.o $(COMMON_OBJS)

CLEANFILES = $(CLIENT_BIN) $(SERVER_BIN) $(TEST_C4_BIN) *.o */*.o
.PHONY: all clean test_c4
=======
TEST_GAME_BIN = test_game_bin
TEST_RPS_BIN = test_rps_bin
TEST_C4_BIN = test_c4_bin
TEST_MATCH_BIN = test_match_bin
TEST_CONV_BIN = test_conv_game_bin

COMMON_OBJS = common/linebuf.o
CLIENT_OBJS = client/core.o client/conv.o games/game.o games/rps.o games/c4.o games/c4_board.o games/tug.o $(COMMON_OBJS)
SERVER_OBJS = server/server.o server/match.o $(COMMON_OBJS)

CLEANFILES = $(CLIENT_BIN) $(SERVER_BIN) $(TEST_GAME_BIN) $(TEST_RPS_BIN) $(TEST_C4_BIN) $(TEST_CONV_BIN) $(TEST_MATCH_BIN) *.o */*.o
.PHONY: all clean test_game test_rps test_c4 test_conv_game test_match
>>>>>>> origin/main

all: $(CLIENT_BIN) $(SERVER_BIN)

$(CLIENT_BIN): $(CLIENT_OBJS)
<<<<<<< HEAD
	$(CC) $(CFLAGS) -o $@ $(CLIENT_OBJS) $(LDFLAGS) $(LIBS) -lcrypto
=======
	$(CC) $(CFLAGS) -o $@ $(CLIENT_OBJS) $(LIBS) -lcrypto
>>>>>>> origin/main

$(SERVER_BIN): $(SERVER_OBJS)
	$(CC) $(CFLAGS) -o $@ $(SERVER_OBJS) $(LDFLAGS) $(LIBS)

test_c4: $(TEST_C4_BIN)
	./$(TEST_C4_BIN)

$(TEST_C4_BIN): test/test_c4.c games/c4_board.c games/c4_board.h
	$(CC) $(CFLAGS) -o $@ test/test_c4.c games/c4_board.c $(LDFLAGS)

test_game: $(TEST_GAME_BIN)
	./$(TEST_GAME_BIN)

$(TEST_GAME_BIN): test/test_game.c games/game.c games/game.h
	$(CC) $(CFLAGS) -o $@ test/test_game.c games/game.c

test_rps: $(TEST_RPS_BIN)
	./$(TEST_RPS_BIN)

$(TEST_RPS_BIN): test/test_rps.c games/rps.c games/game.h
	$(CC) $(CFLAGS) -o $@ test/test_rps.c games/rps.c -lcrypto

test_c4: $(TEST_C4_BIN)
	./$(TEST_C4_BIN)

$(TEST_C4_BIN): test/test_c4.c games/c4_board.c games/c4_board.h
	$(CC) $(CFLAGS) -o $@ test/test_c4.c games/c4_board.c

test_match: $(TEST_MATCH_BIN)
	./$(TEST_MATCH_BIN)

$(TEST_MATCH_BIN): test/test_match.c server/match.c server/match.h
	$(CC) $(CFLAGS) -o $@ test/test_match.c server/match.c

test_conv_game: $(TEST_CONV_BIN)
	./$(TEST_CONV_BIN)

$(TEST_CONV_BIN): test/test_conv_game.c client/conv.c client/conv.h client/core.h games/game.h
	$(CC) $(CFLAGS) -o $@ test/test_conv_game.c client/conv.c

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(CLEANFILES)
