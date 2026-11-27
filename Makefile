CC = gcc
CFLAGS = -Wall -Wextra -std=c11 -D_POSIX_C_SOURCE=200809L -I.
LIBS = -lpthread

CLIENT_BIN = client_app
SERVER_BIN = server_app
TEST_GAME_BIN = test_game_bin
TEST_RPS_BIN = test_rps_bin

COMMON_OBJS = common/linebuf.o
CLIENT_OBJS = client/core.o client/conv.o $(COMMON_OBJS)
SERVER_OBJS = server/server.o server/match.o $(COMMON_OBJS)

CLEANFILES = $(CLIENT_BIN) $(SERVER_BIN) $(TEST_GAME_BIN) $(TEST_RPS_BIN) *.o */*.o
.PHONY: all clean test_game test_rps

# 加入 SERVER_BIN
all: $(CLIENT_BIN) $(SERVER_BIN)

$(CLIENT_BIN): $(CLIENT_OBJS)
	$(CC) $(CFLAGS) -o $@ $(CLIENT_OBJS) $(LIBS)

$(SERVER_BIN): $(SERVER_OBJS)
	$(CC) $(CFLAGS) -o $@ $(SERVER_OBJS) $(LIBS)

test_game: $(TEST_GAME_BIN)
	./$(TEST_GAME_BIN)

$(TEST_GAME_BIN): test/test_game.c games/game.c games/game.h
	$(CC) $(CFLAGS) -o $@ test/test_game.c games/game.c

test_rps: $(TEST_RPS_BIN)
	./$(TEST_RPS_BIN)

$(TEST_RPS_BIN): test/test_rps.c games/rps.c games/game.h
	$(CC) $(CFLAGS) -o $@ test/test_rps.c games/rps.c -lcrypto

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(CLEANFILES)
