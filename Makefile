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
TEST_GAME_BIN = test_game_bin
TEST_RPS_BIN = test_rps_bin
TEST_C4_BIN = test_c4_bin
TEST_MATCH_BIN = test_match_bin
TEST_CONV_BIN = test_conv_game_bin

COMMON_OBJS = common/linebuf.o common/round_vote.o
CLIENT_OBJS = client/core.o client/conv.o client/round_vote_p2p.o games/game.o games/rps.o games/c4.o games/c4_board.o games/tug.o $(COMMON_OBJS)
SERVER_OBJS = server/server.o server/match.o $(COMMON_OBJS)

CLEANFILES = $(CLIENT_BIN) $(SERVER_BIN) $(TEST_GAME_BIN) $(TEST_RPS_BIN) $(TEST_C4_BIN) $(TEST_CONV_BIN) $(TEST_MATCH_BIN) *.o */*.o
.PHONY: all clean test_game test_rps test_c4 test_conv_game test_match

all: $(CLIENT_BIN) $(SERVER_BIN)

$(CLIENT_BIN): $(CLIENT_OBJS)
	$(CC) $(CFLAGS) -o $@ $(CLIENT_OBJS) $(LDFLAGS) $(LIBS) -lcrypto

$(SERVER_BIN): $(SERVER_OBJS)
	$(CC) $(CFLAGS) -o $@ $(SERVER_OBJS) $(LDFLAGS) $(LIBS)

test_game: $(TEST_GAME_BIN)
	./$(TEST_GAME_BIN)

$(TEST_GAME_BIN): test/test_game.c games/game.c games/game.h
	$(CC) $(CFLAGS) -o $@ test/test_game.c games/game.c $(LDFLAGS)

test_rps: $(TEST_RPS_BIN)
	./$(TEST_RPS_BIN)

$(TEST_RPS_BIN): test/test_rps.c games/rps.c games/game.h
	$(CC) $(CFLAGS) -o $@ test/test_rps.c games/rps.c $(LDFLAGS) -lcrypto

test_c4: $(TEST_C4_BIN)
	./$(TEST_C4_BIN)

$(TEST_C4_BIN): test/test_c4.c games/c4_board.c games/c4_board.h
	$(CC) $(CFLAGS) -o $@ test/test_c4.c games/c4_board.c $(LDFLAGS)

test_match: $(TEST_MATCH_BIN)
	./$(TEST_MATCH_BIN)

$(TEST_MATCH_BIN): test/test_match.c server/match.c server/match.h
	$(CC) $(CFLAGS) -o $@ test/test_match.c server/match.c $(LDFLAGS)

test_conv_game: $(TEST_CONV_BIN)
	./$(TEST_CONV_BIN)

$(TEST_CONV_BIN): test/test_conv_game.c client/conv.c client/conv.h client/core.h client/round_vote_p2p.c client/round_vote_p2p.h common/round_vote.c common/round_vote.h games/game.h
	$(CC) $(CFLAGS) -o $@ test/test_conv_game.c client/conv.c client/round_vote_p2p.c common/round_vote.c $(LDFLAGS)

TEST_RV_BIN = test_round_vote_bin

CLEANFILES = $(CLIENT_BIN) $(SERVER_BIN) $(TEST_GAME_BIN) $(TEST_RPS_BIN) $(TEST_C4_BIN) $(TEST_CONV_BIN) $(TEST_MATCH_BIN) $(TEST_RV_BIN) *.o */*.o
.PHONY: all clean test_game test_rps test_c4 test_conv_game test_match test_round_vote

test_round_vote: $(TEST_RV_BIN)
	./$(TEST_RV_BIN)

$(TEST_RV_BIN): test/test_round_vote.c client/round_vote_p2p.c client/round_vote_p2p.h common/round_vote.c common/round_vote.h client/core.h common/protocol.h
	$(CC) $(CFLAGS) -o $@ test/test_round_vote.c client/round_vote_p2p.c common/round_vote.c $(LDFLAGS)

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(CLEANFILES)
