/*
 * common/linebuf.h -- 行緩衝：把 byte stream 切成一行一行的訊息
 *
 * 介面版本：v1（2026-10-11）　實作：common/linebuf.c
 *
 * 為什麼不用 libunp 的 readline：
 *   static 變數 → 一個 process 只能服務一個 fd，多 thread 會互相覆蓋；
 *   blocking read → 會卡住 select 迴圈；Readline 失敗時 exit 整個 process；
 *   超長行被默默截斷 → 分不出「剛好滿」和「過長」。
 *
 * 規則：
 *  - 一條連線（或 stdin）一個 struct linebuf。沒有 global／static 狀態、沒有 malloc。
 *    不同 struct 互不影響；同一個 struct 不可同時被兩個 thread 使用。
 *  - 一行最多 MAX_LINE bytes（含結尾 '\n'）。
 *  - 取出的行：去掉結尾 '\n'，再去掉其前一個 '\r'（容忍 telnet），補 '\0'。
 *  - 連線 EOF 時緩衝區裡沒有 '\n' 的殘留半行：丟棄，不當成訊息。
 *
 * LB_BAD 的兩種原因（呼叫端分不出來也不需要分）：
 *  (1) 過長：緩衝區已滿 MAX_LINE bytes 仍沒有 '\n'。linebuf 會丟掉這一行，
 *      並在之後的 linebuf_feed 中持續丟棄，直到遇到下一個 '\n' 才恢復正常。
 *  (2) 行內含 '\0'（C 字串會被默默截斷，所以直接拒絕）。
 *  怎麼處理由呼叫端決定：peer／server 連線 → 協定違規，關閉連線；
 *  stdin → 只是使用者打太長，顯示「太長」就好。
 *
 * 標準用法：
 *     n = read(fd, tmp, sizeof tmp);
 *     for (size_t off = 0; off < (size_t)n; ) {
 *         off += linebuf_feed(&lb, tmp + off, (size_t)n - off);
 *         while ((r = linebuf_next(&lb, line, sizeof line)) != LB_NONE) {
 *             if (r == LB_BAD) { ... }
 *             else             { ... line 是一則完整的訊息 ... }
 *         }
 *     }
 *  保證：呼叫 linebuf_next 直到回傳 LB_NONE 之後，下一次 linebuf_feed
 *  （n > 0）一定至少吃 1 byte，所以上面的 for 迴圈一定會結束。
 */
#ifndef LINEBUF_H
#define LINEBUF_H

#include <stddef.h>
#include <string.h>
#include "common/protocol.h"

struct linebuf {
    /* 內部狀態，呼叫端不要直接讀寫（放在 header 只是為了能放在 stack 上） */
    char   buf[MAX_LINE];
    size_t len;        /* buf 內有效的 bytes 數 */
    int    skipping;   /* 1 = 正在丟棄過長行的剩餘部分，直到下一個 '\n' */
};

enum { LB_BAD = -1, LB_NONE = 0, LB_LINE = 1 };

void   linebuf_init(struct linebuf *lb){
    if (!lb) return;
    lb->len = 0;
    lb->skipping = 0;
}
/* 把 data 前面一段放進緩衝區，回傳「實際吃了幾 bytes」（可能 < n）。
 * 緩衝區滿了就停，剩下的由呼叫端在 linebuf_next 之後再餵。 */
size_t linebuf_feed(struct linebuf *lb, const char *data, size_t n){
    if (!lb || !data || n == 0) return 0;

    size_t consumed = 0;
    while (consumed < n) {
        char c = data[consumed];

        if (lb->skipping) {
            consumed++;
            if (c == '\n') {
                lb->skipping = 0;
                // 保持 lb->len 為特殊標記，以便後續 linebuf_next 能正確回傳 LB_BAD
            }
        } else {
            if (c == '\0') {
                // 規則 (2)：行內含 '\0' 視為違規，進入略過模式並設定錯誤標記
                lb->skipping = 1;
                lb->len = (size_t)-1;
                consumed++;
            } else if (lb->len >= sizeof(lb->buf)) {
                // 規則 (1)：緩衝區滿了仍無 '\n'（過長），進入略過模式
                lb->skipping = 1;
                lb->len = (size_t)-1;
                consumed++;
            } else {
                lb->buf[lb->len++] = c;
                consumed++;
                if (c == '\n') {
                    // 遇到完整的一行，停止餵入交由 linebuf_next 萃取
                    break;
                }
            }
        }
    }
    return consumed;
}
/* 取出一則完整的行到 out（outsize 必須 >= LINE_BUF_SIZE，否則是呼叫端 bug）。
 * 回傳 LB_LINE：取到一則；LB_NONE：還沒有完整的行；LB_BAD：見上。 */
int    linebuf_next(struct linebuf *lb, char *out, size_t outsize){
    if (!lb || !out) return LB_NONE;

    // 檢查是否有過長或含 '\0' 的錯誤狀態需要回報
    if (lb->len == (size_t)-1) {
        lb->len = 0;
        return LB_BAD;
    }

    // 尋找緩衝區中的換行符號 '\n'
    size_t newline_idx = (size_t)-1;
    for (size_t i = 0; i < lb->len; i++) {
        if (lb->buf[i] == '\n') {
            newline_idx = i;
            break;
        }
    }

    if (newline_idx == (size_t)-1) {
        return LB_NONE;
    }

    // 計算行的實際長度（不含 '\n'）
    size_t line_len = newline_idx;
    // 容忍 telnet：若結尾前有 '\r' 則一併去除
    if (line_len > 0 && lb->buf[line_len - 1] == '\r') {
        line_len--;
    }

    if (line_len >= outsize) {
        line_len = outsize - 1;
    }

    memcpy(out, lb->buf, line_len);
    out[line_len] = '\0';

    // 將已處理完的資料移出緩衝區，保留未處理的剩餘位元組
    size_t remaining = lb->len - (newline_idx + 1);
    if (remaining > 0) {
        memmove(lb->buf, lb->buf + newline_idx + 1, remaining);
    }
    lb->len = remaining;

    return LB_LINE;
}
#endif /* LINEBUF_H */
