if(NOT DEFINED BENCH_BIN OR NOT EXISTS "${BENCH_BIN}")
    message(FATAL_ERROR "BENCH_BIN not found: ${BENCH_BIN}")
endif()

execute_process(
    COMMAND "${BENCH_BIN}" --synthetic-packets 100 --warmup 1 --runs 2 --json
    RESULT_VARIABLE rc
    OUTPUT_VARIABLE out
    ERROR_VARIABLE err
)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "bench_tops_pcap failed (rc=${rc})\nstderr:\n${err}\nstdout:\n${out}")
endif()

foreach(path IN ITEMS
    "input_bytes" "total_messages" "total_rows"
    "decode_only;min_sec" "decode_only;median_sec" "decode_only;mean_sec"
    "decode_only;input_mb_per_sec" "decode_only;msgs_per_sec"
    "end_to_end;min_sec" "end_to_end;median_sec" "end_to_end;mean_sec"
    "end_to_end;input_mb_per_sec" "end_to_end;rows_per_sec"
    "tables;quotes;rows" "tables;trades;rows" "tables;breaks;rows" "tables;official_prices;rows"
    "tables;quotes;rows_per_sec" "tables;trades;rows_per_sec"
    "tables;breaks;rows_per_sec" "tables;official_prices;rows_per_sec"
    "memory;ru_maxrss_kb" "memory;peak_rss_mb")
    string(JSON val ERROR_VARIABLE jerr GET "${out}" ${path})
    string(JSON jtype TYPE "${out}" ${path})
    if(jerr OR NOT jtype STREQUAL "NUMBER" OR val MATCHES "^0(\\.0+)?$" OR val MATCHES "^-")
        message(FATAL_ERROR "Invalid metric ${path}: type=${jtype} val=${val} err=${jerr}\n${out}")
    endif()
endforeach()

string(JSON q GET "${out}" tables quotes rows)
string(JSON t GET "${out}" tables trades rows)
string(JSON b GET "${out}" tables breaks rows)
string(JSON o GET "${out}" tables official_prices rows)
if(NOT q EQUAL 200 OR NOT t EQUAL 100 OR NOT b EQUAL 10 OR NOT o EQUAL 10)
    message(FATAL_ERROR "Unexpected row counts: quotes=${q} trades=${t} breaks=${b} official=${o}")
endif()
