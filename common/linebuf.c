/*
 * common/linebuf.c -- 行緩衝：把 byte stream 切成一行一行的訊息的實作
 */

#include "common/linebuf.h"
#include <string.h>

void linebuf_init(struct linebuf *lb) {
    if (!lb) return;
    lb->len = 0;
    lb->skipping = 0;
}

size_t linebuf_feed(struct linebuf *lb, const char *data, size_t n) {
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
                break;
            } else if (lb->len >= sizeof(lb->buf)) {
                // 規則 (1)：緩衝區滿了仍無 '\n'（過長），進入略過模式
                lb->skipping = (c != '\n');
                lb->len = (size_t)-1;
                consumed++;
                break;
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

int linebuf_next(struct linebuf *lb, char *out, size_t outsize) {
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
