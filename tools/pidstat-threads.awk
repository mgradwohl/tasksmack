# `pidstat -u -t -p <pid> 1 <n>`'s output -> its averages, one row each: "THREAD tid name cpu%", and
# "TOTAL cpu%" for the whole process. Read by tools/measure-idle.sh (awk -f) and tested by
# tests/tools/test_pidstat_threads_awk.py.
#
# Columns are found by header name, since sysstat versions differ in which ones they print. They also
# differ in where: some repeat the header on the "Average:" block, and 12.7.7 prints only the one at the top.
# Either way the first column is one word (the time, 24-hour under LC_ALL=C, or "Average:"), so a position
# read from either header fits the averages' rows.
/ TID / && / %CPU / {
    for (i = 1; i <= NF; i++) { col[$i] = i }
    have = 1
    next
}
have && /^Average:/ {
    tid = $col["TID"]; cpu = $col["%CPU"]; cmd = $col["Command"]
    if (tid == "-") { printf "TOTAL %s\n", cpu }
    else { sub(/^\|__/, "", cmd); printf "THREAD %s %s %s\n", tid, cmd, cpu }
}
