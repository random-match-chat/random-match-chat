#!/bin/bash
# 用法：run.sh <binary> <scenario> [port]   例：run.sh ./server_tsan basic 9100
# 需要 -DRMC_DEBUG 編譯的 binary 才會印 STATS／INVARIANT；TSan 版：gcc -fsanitize=thread -g -O1 -DRMC_DEBUG ...
BIN=$1; SC=$2; PORT=${3:-9100}
RMC_STATS=1 TSAN_OPTIONS="halt_on_error=0 exitcode=66" $BIN $PORT 2> server_$SC.log &
SP=$!
sleep 0.5
python3 "$(dirname "$0")/stress.py" $SC $PORT; RC=$?
sleep 1.5
kill -0 $SP 2>/dev/null && ALIVE=yes || ALIVE=NO
kill $SP 2>/dev/null; wait $SP 2>/dev/null
echo "scenario=$SC client_rc=$RC server_alive_at_end=$ALIVE"
grep -c "ThreadSanitizer" server_$SC.log | sed 's/^/tsan_warnings=/'
grep -E "INVARIANT|BUG|AddressSanitizer|runtime error" server_$SC.log | head -5
grep STATS server_$SC.log | tail -1
