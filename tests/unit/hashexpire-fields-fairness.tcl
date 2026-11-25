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

proc fairness_count_existing {r prefix n} {
    set c 0
    for {set i 0} {$i < $n} {incr i} {
        incr c [$r exists $prefix$i]
    }
    return $c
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
        # Scenario 1 (R14). The big hash has 500 due fields, so it takes 7 visits
        # of 80 fields each. Its fields are due 200 ms after the write, the 10 small
        # hashes 400 ms after it, so the big hash is the index front. The small hashes
        # are all due before the first cron call. Every visit emits one hexpired event
        # with the key name, so the event order shows the visit order. On base the
        # big hash is re-inserted at once and gets all 7 visits before any small
        # hash. With the per-pass list the second big visit comes after the 10 small
        # hashes.
        r flushall
        r config set hash-max-listpack-entries 128
        r config set notify-keyspace-events Ex
        r debug set-active-expire 0
        set rd [valkey_deferring_client]
        assert_equal {1} [psubscribe $rd __keyevent@*__:hexpired]

        set t0 [clock milliseconds]
        set fields {}
        for {set i 0} {$i < 500} {incr i} {
            lappend fields f$i v
        }
        r hsetex big PX 200 FIELDS 500 {*}$fields
        for {set i 0} {$i < 10} {incr i} {
            r hsetex small:$i PX 400 FIELDS 1 f v
        }
        wait_for_condition 100 20 {
            [clock milliseconds] - $t0 > 600
        } else {
            fail "Clock did not pass the field deadlines"
        }

        r debug set-active-expire 1
        wait_for_condition 300 100 {
            [r exists big] == 0 && [fairness_count_existing r small: 10] == 0
        } else {
            fail "Due fields were not reclaimed"
        }

        # 7 visits of big and 10 visits of small, one event each.
        set order {}
        for {set i 0} {$i < 17} {incr i} {
            lappend order [lindex [$rd read] 3]
        }
        $rd close

        set second_big -1
        set seen 0
        for {set i 0} {$i < [llength $order]} {incr i} {
            if {[lindex $order $i] eq "big"} {
                incr seen
                if {$seen == 2} {
                    set second_big $i
                    break
                }
            }
        }
        set smalls_before 0
        for {set i 0} {$i < $second_big} {incr i} {
            if {[string match small:* [lindex $order $i]]} {
                incr smalls_before
            }
        }
        if {$smalls_before != 10} {
            fail "Big hash got a second visit before the small due hashes: order was $order"
        }
        fairness_index_ok r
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
