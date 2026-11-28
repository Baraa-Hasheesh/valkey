# FIELDS active expiry fairness. A hash that is still due after the 80-field cap
# must not hold the DB budget: the other due hashes in the DB get a turn first.
# DEBUG HFE-INDEX-CHECK must reply OK after each test.

proc fairness_index_ok {r} {
    if {[catch {$r debug hfe-index-check} res]} {
        fail "HFE index check failed: $res"
    }
    assert_equal OK $res
}

proc fairness_fields_visited {r} {
    if {[catch {$r debug hfe-fields-stats} res]} {
        fail "DEBUG HFE-FIELDS-STATS is not available: $res"
    }
    return [dict get $res visited]
}

proc fairness_count_hlen_one {r prefix n} {
    set c 0
    for {set i 0} {$i < $n} {incr i} {
        if {[catch {set len [$r hlen $prefix$i]}] == 0 && $len == 1} {
            incr c
        }
    }
    return $c
}

start_server {tags {"hashexpire external:skip"}} {
    test {FIELDS fairness: due small hashes get a turn between two visits of a big due hash} {
        # Scenario 1 (R14). The big hash has 200 due fields, so it takes 3 visits of
        # at most 80 fields. Its fields are due before the small hashes' fields, so it
        # is the index front. Every visit emits one hexpired event with the key name,
        # so the event order shows the visit order. The loop pops up to 1024 due hashes
        # per call (ACTIVE_EXPIRE_FIELDS_BATCH), so more than 1024 small hashes are
        # needed: the first batch is the big hash and 1023 smalls, and the big hash's
        # second visit can only come before the last 77 smalls if it is not held.
        # The smalls are due more than one index window (8192 ms) after the big hash,
        # so the big hash is the earliest window: the window order is deterministic
        # (entries inside one window are not sorted).
        # A still-due hash is held until the pass ends, so its second visit comes
        # after all the small hashes. Without the hold the events show big before the
        # last smalls, and the test fails. A pass that ends on the time cap re-inserts
        # the held hash, and it is the front again. So under valgrind, a wrong order
        # after a time cap is retried.
        set nsmall 1100
        r flushall
        r config set hash-max-listpack-entries 128
        r config set notify-keyspace-events Ex
        r config set active-expire-effort 10
        set rd [valkey_deferring_client]
        assert_equal {1} [psubscribe $rd __keyevent@*__:hexpired]
        set wr [valkey_deferring_client]
        set fields {}
        for {set i 0} {$i < 200} {incr i} {
            lappend fields f$i v
        }

        set decided 0
        for {set attempt 0} {$attempt < 10 && !$decided} {incr attempt} {
            r flushall
            r debug set-active-expire 0
            r hsetex big PX 100 FIELDS 200 {*}$fields
            # Pipelined writes: the small hashes are all written within a few ms.
            for {set i 0} {$i < $nsmall} {incr i} {
                $wr hsetex small:$i PX 8500 FIELDS 1 f v
            }
            for {set i 0} {$i < $nsmall} {incr i} {
                $wr read
            }
            # Every small field is due 8500 ms after its own write, so wait from the
            # last write: all due fields are due before active expiry is enabled.
            set written [clock milliseconds]
            wait_for_condition 500 20 {
                [clock milliseconds] - $written > 8700
            } else {
                fail "Clock did not pass the field deadlines"
            }

            # Enable active expiry and keep the server busy past the next serverCron in
            # the same EXEC, so the first pass is a serverCron slow cycle (43 ms at
            # effort 10) and not a fast cycle from beforeSleep.
            set cap_before [s expired_time_cap_reached_count]
            r multi
            r debug set-active-expire 1
            r debug sleep 0.2
            r exec
            wait_for_condition 300 100 {
                [r dbsize] == 0
            } else {
                fail "Due fields were not reclaimed"
            }
            set capped [expr {[s expired_time_cap_reached_count] != $cap_before}]

            # 3 visits of big and one visit of each small hash, one event each.
            set order {}
            for {set i 0} {$i < 3 + $nsmall} {incr i} {
                lappend order [lindex [$rd read] 3]
            }
            fairness_index_ok r

            set second_big [lsearch -start [expr {[lsearch $order big] + 1}] $order big]
            set smalls_before [llength [lsearch -all [lrange $order 0 $second_big] small:*]]
            if {$smalls_before == $nsmall} {
                set decided 1
            } elseif {!$capped || !$::valgrind} {
                fail "Big hash got a second visit at index $second_big, after $smalls_before of $nsmall small due hashes (first few after it: [lrange $order [expr {$second_big - 2}] [expr {$second_big + 2}]])"
            } else {
                puts "FIELDS fairness: time cap hit with a second big visit at index $second_big, retrying"
            }
        }
        $rd close
        $wr close
        r config set active-expire-effort 1
        if {!$decided} {
            # Every attempt hit the time cap. Only valgrind is that slow.
            assert {$::valgrind}
            puts "FIELDS fairness: every attempt hit the time cap, order not checked"
        } else {
            puts "FIELDS fairness: order checked after $attempt attempt(s)"
        }
    }

    test {FIELDS fairness: a hash with 200 due fields takes three visits (80-field cap kept)} {
        # Keep-working (R14 read with R16): the per-key cap of 80 fields per visit is
        # unchanged. 200 due fields need visits of 80, 80 and 40.
        r flushall
        r config set hash-max-listpack-entries 128
        r debug set-active-expire 1
        set fields {}
        for {set i 0} {$i < 200} {incr i} {
            lappend fields f$i v
        }
        set before [fairness_fields_visited r]
        r hsetex h PX 100 FIELDS 200 {*}$fields
        wait_for_condition 300 100 {
            [r exists h] == 0
        } else {
            fail "Due fields were not reclaimed"
        }
        assert_equal 3 [expr {[fairness_fields_visited r] - $before}]
        fairness_index_ok r
    }

    test {FIELDS fairness: a 1500-field due hash is fully reclaimed with the index OK} {
        # Keep-working: no key is lost when a hash needs many visits and its list
        # entry is drained at the end of the pass.
        r flushall
        r config set hash-max-listpack-entries 128
        r debug set-active-expire 1
        set fields {}
        for {set i 0} {$i < 1500} {incr i} {
            lappend fields f$i v
        }
        r hsetex big PX 100 FIELDS 1500 {*}$fields
        r hsetex keep PX 86400000 FIELDS 1 f v
        wait_for_condition 300 100 {
            [r exists big] == 0
        } else {
            fail "Large due hash was not fully reclaimed"
        }
        assert_equal 1 [r hlen keep]
        fairness_index_ok r
    }
}

start_server {tags {"hashexpire external:skip slow"}} {
    test {FIELDS fairness: the time cap ends a pass with held hashes, and every key is still reclaimed} {
        # Scenario 2 (R14, AC3). Every due hash has 200 due fields, so each visit hits the 80-field cap and
        # holds its hash. The pass ends on the time limit (expired_time_cap_reached_count moves) while the
        # held list is non-empty. The held hashes are re-inserted when the pass ends, so later cycles finish
        # them. No key is lost, and DEBUG HFE-INDEX-CHECK is OK.
        r flushall
        r config set hash-max-listpack-entries 128
        r debug set-active-expire 0
        set rd [valkey_deferring_client]
        set n 300
        set fields {}
        for {set i 0} {$i < 200} {incr i} {
            lappend fields f$i v
        }
        for {set i 0} {$i < $n} {incr i} {
            $rd hsetex due:$i PX 100 FIELDS 200 {*}$fields
            $rd hset due:$i far v
        }
        for {set i 0} {$i < 2 * $n} {incr i} {
            $rd read
        }
        $rd close
        # Wait until every due field is past due on the clock, with no fixed sleep.
        set due_ms [expr {[clock milliseconds] + 100}]
        wait_for_condition 50 50 {
            [clock milliseconds] > $due_ms + 50
        } else {
            fail "Clock did not pass the due time"
        }
        set cap_before [s expired_time_cap_reached_count]
        r debug set-active-expire 1
        wait_for_condition 300 100 {
            [s expired_time_cap_reached_count] > $cap_before
        } else {
            fail "The time cap was not reached while hashes were due"
        }
        fairness_index_ok r
        wait_for_condition 300 100 {
            [fairness_count_hlen_one r due: $n] == $n
        } else {
            fail "Due fields were not reclaimed from every hash"
        }
        assert_equal $n [r dbsize]
        fairness_index_ok r
    }
}
