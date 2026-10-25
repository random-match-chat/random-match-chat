import socket
import sys

def main():
    server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    server.bind(('127.0.0.1', 8888))
    server.listen(1)
    print("=== [Test Server] 啟動，監聽 127.0.0.1:8888 ===")
    print("等待 Client 連線...")

    conn, addr = server.accept()
    print(f"\n[Test Server] Client 已連線: {addr}")

    f = conn.makefile('r')

    # 1. 驗證 LOGIN
    login_line = f.readline().strip()
    print(f"[Test Server 收到] {login_line}")
    assert login_line.startswith("LOGIN "), "格式錯誤: 預期收到 LOGIN"
    parts = login_line.split()
    nick = parts[1]
    p2p_port = parts[2]
    print(f" -> 驗證成功: 暱稱={nick}, P2P監聽Port={p2p_port}")

    # 2. 驗證 TAGS
    tags_line = f.readline().strip()
    print(f"[Test Server 收到] {tags_line}")
    assert tags_line.startswith("TAGS "), "格式錯誤: 預期收到 TAGS"
    print(" -> 驗證成功: 標籤格式正確")

    # 3. 模擬 Server 發送 CONNECTED 觸發 Client v0 的對話開始
    print("\n[Test Server] 模擬配對撮合，送出 'CONNECTED 101' ...")
    conn.sendall(b"CONNECTED 101\n")

    # 4. 監聽 Client 是否送出 DONE 或 QUIT
    print("[Test Server] 監聽 Client 後續動作 (/skip 或 /quit) ...")
    while True:
        line = f.readline()
        if not line:
            print("[Test Server] Client 連線已關閉 (EOF)")
            break
        msg = line.strip()
        print(f"[Test Server 收到] {msg}")
        if msg.startswith("DONE"):
            print(" -> 驗證成功: Client 正確送出 DONE 結束 Session")
        elif msg == "QUIT":
            print(" -> 驗證成功: Client 正確送出 QUIT 結束程式")
            break

    conn.close()
    server.close()
    print("=== [Test Server] 測試結束 ===")

if __name__ == '__main__':
    main()
