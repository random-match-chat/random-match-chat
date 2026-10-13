# 編譯器與參數
CC = gcc
CFLAGS = -Wall -Wextra -std=c11 -D_POSIX_C_SOURCE=200809L -I.
LIBS = 

# 產出的執行檔
CLIENT_BIN = client_app
SERVER_BIN = server_app

# 各模組所需的 Object 檔
COMMON_OBJS = common/linebuf.o
CLIENT_OBJS = client/core.o client/conv.o $(COMMON_OBJS)
SERVER_OBJS = server/server.o server/match.o $(COMMON_OBJS)

# 暫存與清理清單
CLEANFILES = $(CLIENT_BIN) $(SERVER_BIN) *.o */*.o

.PHONY: all clean

# 預設目標（目前 Server 尚未有 main，先編 client_app）
all: $(CLIENT_BIN)

# Client 執行檔連結
$(CLIENT_BIN): $(CLIENT_OBJS)
	$(CC) $(CFLAGS) -o $@ $(CLIENT_OBJS) $(LIBS)

# Server 執行檔連結（等 Server 完成後可加入 all）
$(SERVER_BIN): $(SERVER_OBJS)
	$(CC) $(CFLAGS) -o $@ $(SERVER_OBJS) $(LIBS)

# 通用編譯規則：.c 編譯成 .o
%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(CLEANFILES)
