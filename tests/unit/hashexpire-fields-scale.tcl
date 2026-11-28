# FIELDS active expiry scale run: 100000 hashes with a far-future field and
# 1000 hashes with a field due in 100 ms. The due fields must be reclaimed in
# bounded time, so the cycle cost follows the due hashes and not the volatile
# hashes (R19, R28). Kept in its own file because it is slow.

start_server {tags {"hashexpire external:skip slow"}} {
    test {FIELDS scale: 1000 due hashes among 100000 volatile hashes are reclaimed} {
        r flushall
        r config set hash-max-listpack-entries 128
        r debug set-active-expire 1
        set rd [valkey_deferring_client]
        set far 100000
        set due 1000
        # Pipeline the creates in batches, so the setup stays short.
        set batch 1000
        for {set base 0} {$base < $far} {incr base $batch} {
            for {set i $base} {$i < $base + $batch} {incr i} {
                $rd hsetex far:$i PX 86400000 FIELDS 1 f v
            }
            for {set i $base} {$i < $base + $batch} {incr i} {
                $rd read
            }
        }
        # The clock starts when the due hashes are created, so the bound covers
        # the whole path from the due write to the reclaim.
        set start [clock milliseconds]
        for {set i 0} {$i < $due} {incr i} {
            $rd hsetex due:$i PX 100 FIELDS 1 due v
            $rd hsetex due:$i PX 86400000 FIELDS 1 far v
        }
        for {set i 0} {$i < $due} {incr i} {
            $rd read
            $rd read
        }
        $rd close
        set written [clock milliseconds]
        set cpu_before [s expire_cycle_cpu_milliseconds]
        set cap_before [s expired_time_cap_reached_count]
        set fields_before [s expired_fields]

        assert_equal [expr {$far + $due}] [r dbsize]
        # HLEN drops only when the expired field is really reclaimed. HEXISTS is lazy.
        wait_for_condition 50 100 {
            [r hlen due:[expr {$due - 1}]] == 1
        } else {
            puts "FIELDS scale diag (failed): write=[expr {$written - $start}] ms reclaim=[expr {[clock milliseconds] - $written}] ms cycle_cpu=[expr {[s expire_cycle_cpu_milliseconds] - $cpu_before}] ms cap_hits=[expr {[s expired_time_cap_reached_count] - $cap_before}] expired_fields=[expr {[s expired_fields] - $fields_before}] hlen_due999=[r hlen due:999]"
            fail "Last due hash was not reclaimed within 5 s"
        }
        set elapsed [expr {[clock milliseconds] - $start}]
        puts "FIELDS scale: last due field reclaimed after ${elapsed} ms"
        puts "FIELDS scale diag: write=[expr {$written - $start}] ms reclaim=[expr {[clock milliseconds] - $written}] ms cycle_cpu=[expr {[s expire_cycle_cpu_milliseconds] - $cpu_before}] ms cap_hits=[expr {[s expired_time_cap_reached_count] - $cap_before}] expired_fields=[expr {[s expired_fields] - $fields_before}]"

        for {set i 0} {$i < $due} {incr i} {
            assert_equal 1 [r hlen due:$i]
            assert_equal 1 [r hexists due:$i far]
        }
        # Far-future hashes are untouched.
        assert_equal 1 [r hexists far:0 f]
        assert_equal 1 [r hexists far:[expr {$far - 1}] f]
        assert_equal OK [r debug hfe-index-check]
    }
}

start_server {tags {"hashexpire external:skip slow"}} {
    test {FIELDS budget: a time cap mid-DB leaves due hashes for the next cycle} {
        # Scenario 3 (R16). Active expire is off while about 100000 hashes come due,
        # so the first cycle has the whole DB to do. The time cap must stop it
        # mid-DB (expired_time_cap_reached_count moves), and the rest are reclaimed
        # on later cycles. Uses the existing INFO counter, no new C code (C4 rejected).
        # Under valgrind a smaller DB still hits the cap, and the wait is longer.
        r flushall
        r config set hash-max-listpack-entries 128
        r debug set-active-expire 0
        set rd [valkey_deferring_client]
        set n [expr {$::valgrind ? 10000 : 100000}]
        set batch 1000
        for {set base 0} {$base < $n} {incr base $batch} {
            for {set i $base} {$i < $base + $batch} {incr i} {
                $rd hsetex cap:$i PX 100 FIELDS 1 f v
            }
            for {set i $base} {$i < $base + $batch} {incr i} {
                $rd read
            }
        }
        $rd close
        # Wait until the last field is past due on the clock, with no fixed sleep.
        set due_ms [expr {[clock milliseconds] + 100}]
        wait_for_condition 50 50 {
            [clock milliseconds] > $due_ms + 50
        } else {
            fail "Clock did not pass the due time"
        }
        set cap_before [s expired_time_cap_reached_count]
        r debug set-active-expire 1
        wait_for_condition [expr {$::valgrind ? 1200 : 300}] 100 {
            [r dbsize] == 0
        } else {
            fail "Due hashes were not all reclaimed after the cap"
        }
        set cap_after [s expired_time_cap_reached_count]
        assert {$cap_after > $cap_before}
        assert_equal OK [r debug hfe-index-check]
    }
}

start_server {tags {"hashexpire external:skip slow"}} {
    test {FIELDS budget: a capped cycle reclaims more than one hash of a large due batch} {
        # A pass pops a batch of due hashes before its first visit, and re-inserts
        # the unvisited ones when the time cap stops it. If that pop and re-insert
        # cost more than the cycle budget (valgrind, a loaded host), every capped
        # cycle reclaims a single hash. Capped cycles must still make progress.
        r flushall
        r debug set-active-expire 0
        set rd [valkey_deferring_client]
        set n 2000
        for {set i 0} {$i < $n} {incr i} {
            $rd hsetex batch:$i PX 100 FIELDS 1 f v
        }
        for {set i 0} {$i < $n} {incr i} {
            $rd read
        }
        $rd close
        set due_ms [expr {[clock milliseconds] + 100}]
        wait_for_condition 50 50 {
            [clock milliseconds] > $due_ms + 50
        } else {
            fail "Clock did not pass the due time"
        }
        set cap_before [s expired_time_cap_reached_count]
        set fields_before [s expired_fields]
        r debug set-active-expire 1
        # Stop when all are reclaimed, or after 50 capped cycles.
        wait_for_condition 600 100 {
            [r dbsize] == 0 || [s expired_time_cap_reached_count] - $cap_before >= 50
        } else {
            fail "Due hashes were neither reclaimed nor capped"
        }
        set caps [expr {[s expired_time_cap_reached_count] - $cap_before}]
        set fields [expr {[s expired_fields] - $fields_before}]
        puts "FIELDS capped cycles: caps=$caps expired_fields=$fields dbsize=[r dbsize]"
        assert_morethan_equal $fields [expr {4 * $caps}]
        assert_equal OK [r debug hfe-index-check]
    }
}

start_server {tags {"hashexpire external:skip slow"}} {
    test {FIELDS budget: a lone hash with many due fields drains within the budget} {
        # Scenario 4 (P2). One hash whose fields are all due at once, and nothing
        # else to do. The budget is almost unused, so the pass must keep visiting
        # the hash until it is empty, and not take only 80 fields per cycle. On the
        # review's measure, 100000 fields took 31.4 s with the hash held per cycle,
        # against 0.6 s on base. The bound is 5 s; under valgrind the DB is smaller.
        r flushall
        r config set hash-max-listpack-entries 128
        r debug set-active-expire 0
        set n [expr {$::valgrind ? 5000 : 50000}]
        set batch 1000
        for {set base 0} {$base < $n} {incr base $batch} {
            set pairs {}
            set names {}
            for {set i $base} {$i < $base + $batch} {incr i} {
                lappend pairs f$i v
                lappend names f$i
            }
            r hset big {*}$pairs
            # Due 100 ms from now, so the whole hash is due at one ms.
            r hpexpire big 100 FIELDS $batch {*}$names
        }
        assert_equal $n [r hlen big]
        set due_ms [expr {[clock milliseconds] + 100}]
        wait_for_condition 50 50 {
            [clock milliseconds] > $due_ms + 50
        } else {
            fail "Clock did not pass the field deadline"
        }
        r debug set-active-expire 1
        wait_for_condition [expr {$::valgrind ? 600 : 50}] 100 {
            [r exists big] == 0
        } else {
            fail "Lone hash with $n due fields was not drained within the budget, [r hlen big] fields left"
        }
        assert_equal OK [r debug hfe-index-check]
    }
}


start_server {tags {"hashexpire external:skip slow"}} {
    test {FIELDS reclaim: 100000 hashes due in one window are all reclaimed in bounded time} {
        # Scenario 5 (P1). Every hash has one field due at the same ms, set with an
        # absolute deadline, so they all sit in one index bucket. Reclaiming them must
        # cost about the number of hashes, not its square. The review measured 46614 of
        # 100000 reclaimed in 16 s on head, against all of them in 75 ms on base. The
        # bound is 5 s; under valgrind the DB is smaller and the bound is longer.
        r flushall
        r config set hash-max-listpack-entries 128
        r debug set-active-expire 0
        set n [expr {$::valgrind ? 10000 : 100000}]
        set rd [valkey_deferring_client]
        set batch 1000
        # The deadline is far enough ahead that every write is in before it passes.
        set deadline [expr {[clock milliseconds] + 10000}]
        for {set base 0} {$base < $n} {incr base $batch} {
            for {set i $base} {$i < $base + $batch} {incr i} {
                $rd hset h:$i f v
                $rd hpexpireat h:$i $deadline FIELDS 1 f
            }
            for {set i $base} {$i < $base + $batch} {incr i} {
                $rd read
                $rd read
            }
        }
        $rd close
        wait_for_condition 300 50 {
            [clock milliseconds] > $deadline + 50
        } else {
            fail "Clock did not pass the deadline"
        }
        set cpu_before [s expire_cycle_cpu_milliseconds]
        set t0 [clock milliseconds]
        r debug set-active-expire 1
        wait_for_condition [expr {$::valgrind ? 1200 : 50}] 100 {
            [r dbsize] == 0
        } else {
            fail "Due hashes in one window were not all reclaimed within the bound, [r dbsize] keys left"
        }
        puts "FIELDS reclaim diag: n=$n reclaim=[expr {[clock milliseconds] - $t0}] ms cycle_cpu=[expr {[s expire_cycle_cpu_milliseconds] - $cpu_before}] ms"
        assert_equal OK [r debug hfe-index-check]
    }
}

start_server {tags {"hashexpire external:skip slow"}} {
    test {FIELDS reclaim: random-order expiries in one window do not rewalk the straddling bucket} {
        # 200 hashes due at the same ms make the index bucket of one 8192 ms window
        # a hashtable, and 100000 more hashes due across the rest of that window, in
        # random order, join it. Once the window starts, the bucket holds due and
        # non-due hashes. Reclaiming them must cost about the number of hashes. If
        # every pop walks the non-due entries of the bucket again, the expire cycle
        # runs at its time cap for the whole window instead.
        if {$::valgrind} {
            # The CPU bound below does not hold under valgrind.
            return
        }
        r flushall
        r config set hash-max-listpack-entries 128
        set n 100000
        set early 200
        set total [expr {$n + $early}]
        # expire_cycle_cpu_milliseconds is wall-clock time, so sanitizer builds and
        # loaded hosts inflate it. Measure the cost of reclaiming 100000 fields on
        # this server first, with every field already due when the cycle starts, and
        # scale the bound by it.
        r debug set-active-expire 0
        set fill_start [clock milliseconds]
        set rd [valkey_deferring_client]
        set batch 1000
        for {set base 0} {$base < $n} {incr base $batch} {
            for {set i $base} {$i < $base + $batch} {incr i} {
                $rd hset b:$i f v keep k
                $rd hpexpire b:$i 1 FIELDS 1 f
            }
            for {set i $base} {$i < $base + $batch} {incr i} {
                $rd read
                $rd read
            }
        }
        $rd close
        set fill_ms [expr {[clock milliseconds] - $fill_start}]
        after 2
        set cpu_before [s expire_cycle_cpu_milliseconds]
        set fields_before [s expired_fields]
        r debug set-active-expire 1
        wait_for_condition 400 50 {
            [s expired_fields] - $fields_before == $n
        } else {
            fail "Due fields were not all reclaimed, [expr {[s expired_fields] - $fields_before}] of $n"
        }
        set base_cpu [expr {[s expire_cycle_cpu_milliseconds] - $cpu_before}]
        r flushall
        # The window starts after every write is in, so nothing is due during setup.
        # The writes below are the same as the ones above, so a slow build gets a
        # later window.
        set lead [expr {max(20000, 8192 + 2 * $fill_ms)}]
        set end [expr {(([clock milliseconds] + $lead) / 8192) * 8192 + 8192}]
        set start [expr {$end - 8192}]
        set rd [valkey_deferring_client]
        for {set i 0} {$i < $early} {incr i} {
            $rd hset w:e$i f v keep k
            $rd hpexpireat w:e$i [expr {$end - 5}] FIELDS 1 f
        }
        for {set i 0} {$i < $early} {incr i} {
            $rd read
            $rd read
        }
        # 48271 is coprime with n, so i -> i * 48271 mod n visits every slot once,
        # in an order unrelated to the expiry.
        set batch 1000
        for {set base 0} {$base < $n} {incr base $batch} {
            for {set i $base} {$i < $base + $batch} {incr i} {
                set j [expr {($i * 48271) % $n}]
                $rd hset w:$i f v keep k
                $rd hpexpireat w:$i [expr {$start + 2 + ($j * (8192 - 30)) / $n}] FIELDS 1 f
            }
            for {set i $base} {$i < $base + $batch} {incr i} {
                $rd read
                $rd read
            }
        }
        $rd close
        if {[clock milliseconds] >= $start} {
            fail "Setup ran past the window start"
        }
        set cpu_before [s expire_cycle_cpu_milliseconds]
        set cap_before [s expired_time_cap_reached_count]
        set fields_before [s expired_fields]
        # Wait until the window ends, then up to 20 s more.
        wait_for_condition [expr {($end - [clock milliseconds]) / 100 + 200}] 100 {
            [s expired_fields] - $fields_before == $total
        } else {
            fail "Fields of one window were not all reclaimed, [expr {[s expired_fields] - $fields_before}] of $total"
        }
        set cpu [expr {[s expire_cycle_cpu_milliseconds] - $cpu_before}]
        set caps [expr {[s expired_time_cap_reached_count] - $cap_before}]
        puts "FIELDS straddle diag: n=$total cycle_cpu=$cpu ms cap_hits=$caps base_cpu=$base_cpu ms fill=$fill_ms ms"
        assert_equal $total [r dbsize]
        # A release build reclaims these 100200 fields with about 125 ms of expire
        # CPU and no time cap. A rewalk of the bucket keeps the cycle at its time cap
        # for the whole window, about 1750 ms.
        assert_lessthan $cpu [expr {max(600, 4 * $base_cpu)}]
    }
}
