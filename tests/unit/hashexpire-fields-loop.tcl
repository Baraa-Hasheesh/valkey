# FIELDS active expiry as a per-DB loop over the volatile index. Small-scale
# tests. The 100000-hash scale run lives in hashexpire-fields-scale.tcl.
# DEBUG HFE-INDEX-CHECK must reply OK after each test.

proc fields_loop_index_ok {r} {
    if {[catch {$r debug hfe-index-check} res]} {
        fail "HFE index check failed: $res"
    }
    assert_equal OK $res
}

start_server {tags {"hashexpire external:skip"}} {
    test {FIELDS loop: due fields are reclaimed and far-future fields are kept} {
        r flushall
        r config set hash-max-listpack-entries 128
        r debug set-active-expire 1
        set n 200
        for {set i 0} {$i < $n} {incr i} {
            r hsetex due:$i PX 100 FIELDS 1 due v
            r hsetex due:$i PX 86400000 FIELDS 1 far v
            r hsetex far:$i PX 86400000 FIELDS 2 due v far v
        }
        # HEXISTS is lazy and hides an expired field before it is reclaimed, so
        # wait on HLEN, which drops only when the field is really removed.
        wait_for_condition 300 100 {
            [r hlen due:0] == 1 && [r hlen due:[expr {$n - 1}]] == 1
        } else {
            fail "Due fields were not reclaimed"
        }
        for {set i 0} {$i < $n} {incr i} {
            assert_equal 0 [r hexists due:$i due]
            assert_equal 1 [r hexists due:$i far]
            assert_equal 1 [r hexists far:$i due]
        }
        fields_loop_index_ok r
    }

    test {FIELDS loop: a hash with no due field is not visited} {
        # Positive control: a due hash in the same DB, reclaimed first. After it,
        # the expired_fields counter must move by exactly the control's one field.
        # Far-future hashes must add nothing.
        r flushall
        r config set hash-max-listpack-entries 128
        r debug set-active-expire 1
        for {set i 0} {$i < 100} {incr i} {
            r hsetex far:$i PX 86400000 FIELDS 1 f v
        }
        r hsetex control PX 100 FIELDS 1 f v
        set before [s expired_fields]
        wait_for_condition 300 100 {
            [r exists control] == 0
        } else {
            fail "Control hash was not reclaimed"
        }
        set after [s expired_fields]
        assert_equal 1 [expr {$after - $before}]
        for {set i 0} {$i < 100} {incr i} {
            assert_equal 1 [r hexists far:$i f]
        }
        fields_loop_index_ok r
    }

    test {FIELDS loop: due fields in a hashtable-encoded hash are reclaimed} {
        r flushall
        r config set hash-max-listpack-entries 2
        r debug set-active-expire 1
        r hsetex h PX 100 FIELDS 3 a 1 b 2 c 3
        r hsetex h2 PX 86400000 FIELDS 3 a 1 b 2 c 3
        assert_equal hashtable [r object encoding h]
        wait_for_condition 300 100 {
            [r hlen h] == 0
        } else {
            fail "Hashtable hash due fields were not reclaimed"
        }
        assert_equal 3 [r hlen h2]
        fields_loop_index_ok r
    }

    test {FIELDS loop: partial reclaim keeps the remaining volatile field} {
        r flushall
        r config set hash-max-listpack-entries 128
        r debug set-active-expire 1
        r hsetex h PX 100 FIELDS 1 due v
        r hsetex h PX 86400000 FIELDS 1 far v
        wait_for_condition 300 100 {
            [r hlen h] == 1
        } else {
            fail "Due field was not reclaimed"
        }
        assert_equal 1 [r hexists h far]
        fields_loop_index_ok r
    }

    test {FIELDS loop: INFO keeps expired_keys_with_volatile_items_stale_perc in range} {
        # D5 a keeps the field name. Only the range is stable, not the value.
        r flushall
        r debug set-active-expire 1
        r hsetex h PX 100 FIELDS 1 f v
        wait_for_condition 300 100 {
            [r hexists h f] == 0
        } else {
            fail "Due field was not reclaimed"
        }
        set line [s expired_keys_with_volatile_items_stale_perc]
        assert {$line >= 0 && $line <= 100}
    }

    test {FIELDS loop: a due hash is reclaimed with active expire on after a DB flush} {
        r flushall
        r config set hash-max-listpack-entries 128
        r debug set-active-expire 1
        r hsetex h PX 100 FIELDS 1 f v
        r flushdb
        # The flushed hash is gone, and a later due hash is still reclaimed.
        r hsetex h2 PX 100 FIELDS 1 f v
        wait_for_condition 300 100 {
            [r hexists h2 f] == 0
        } else {
            fail "Due field after flush was not reclaimed"
        }
        fields_loop_index_ok r
    }

    test {FIELDS loop: DEBUG HFE-INDEX-CHECK is OK after a mixed workload} {
        r flushall
        r config set hash-max-listpack-entries 2
        r debug set-active-expire 1
        for {set i 0} {$i < 20} {incr i} {
            r hsetex m:$i PX [expr {50 + $i * 20}] FIELDS 3 a 1 b 2 c 3
            r hsetex p:$i PX 86400000 FIELDS 1 a 1
        }
        wait_for_condition 300 100 {
            [r hexists m:19 a] == 0
        } else {
            fail "Mixed workload due fields were not reclaimed"
        }
        fields_loop_index_ok r
    }
}

start_server {tags {"hashexpire external:skip"}} {
    start_server {tags {"hashexpire needs:repl external:skip"}} {
        set primary [srv -1 client]
        set replica [srv 0 client]
        set primary_host [srv -1 host]
        set primary_port [srv -1 port]

        test {FIELDS loop: a replica holds a due field until it is promoted} {
            $primary flushall
            $primary debug set-active-expire 0
            $replica replicaof $primary_host $primary_port
            wait_for_condition 100 100 {
                [string match {*master_link_status:up*} [$replica info replication]]
            } else {
                fail "Replica did not sync"
            }
            # Absolute expiry, so the replica sees the same deadline as the primary.
            set due_ms [expr {[clock milliseconds] + 300}]
            $primary hsetex h PXAT $due_ms FIELDS 1 f v
            wait_for_condition 100 100 {
                [$replica exists h] == 1
            } else {
                fail "Replica did not get the hash"
            }
            # Wait until the field is past due on the clock, without a fixed sleep.
            wait_for_condition 100 50 {
                [clock milliseconds] > $due_ms + 200
            } else {
                fail "Clock did not pass the field deadline"
            }
            # A replica does not run the FIELDS job, so the due field stays.
            # HLEN counts the expired field, so it still reports 1.
            assert_equal 1 [$replica hlen h]

            $replica replicaof no one
            wait_for_condition 300 100 {
                [$replica exists h] == 0
            } else {
                fail "Promoted replica did not reclaim the due field"
            }
            $primary debug set-active-expire 1
            assert_equal OK [$replica debug hfe-index-check]
        }
    }
}

# Round 2: the FIELDS loop counters from DEBUG HFE-FIELDS-STATS (C1). The reply is a
# map of visited, requeued, and fast_cycles, monotonic since startup or the last
# CONFIG RESETSTAT. These tests fail until C1 is merged.
proc fields_loop_stats {r} {
    if {[catch {$r debug hfe-fields-stats} res]} {
        fail "DEBUG HFE-FIELDS-STATS is not available: $res"
    }
    return $res
}

# Number of keys prefix:0 .. prefix:(n-1) that still exist.
proc count_existing {prefix n} {
    set c 0
    for {set i 0} {$i < $n} {incr i} {
        incr c [r exists $prefix$i]
    }
    return $c
}

start_server {tags {"hashexpire external:skip"}} {
    test {FIELDS loop: far-future hashes are not visited} {
        # Scenario 2 (R17, R18): with only far-future fields, a DB costs one front
        # estimate, so the visited counter does not move over one second.
        r flushall
        r config set hash-max-listpack-entries 128
        r debug set-active-expire 1
        for {set i 0} {$i < 1000} {incr i} {
            r hsetex far:$i PX 86400000 FIELDS 1 f v
        }
        set before [dict get [fields_loop_stats r] visited]
        set t0 [clock milliseconds]
        wait_for_condition 50 50 {
            [clock milliseconds] - $t0 >= 1000
        } else {
            fail "Clock did not advance one second"
        }
        assert_equal $before [dict get [fields_loop_stats r] visited]
        fields_loop_index_ok r
    }

    test {FIELDS loop: a due front starts a fast cycle with a zero stale percentage} {
        # Scenario 6 (gate, R15). Run hz 1 so the fast cycle is the one that reclaims.
        r flushall
        r config set hash-max-listpack-entries 128
        r debug set-active-expire 1
        r config set hz 1
        set fast_before [dict get [fields_loop_stats r] fast_cycles]
        # Nothing has been reclaimed yet in this server, so the stat is still zero.
        # INFO prints this field with %.2f, so compare against the formatted zero.
        assert_equal 0.00 [s expired_keys_with_volatile_items_stale_perc]
        r hsetex due PX 100 FIELDS 1 f v
        wait_for_condition 100 100 {
            [r hexists due f] == 0
        } else {
            fail "Due field was not reclaimed"
        }
        assert {[dict get [fields_loop_stats r] fast_cycles] > $fast_before}
        # A burst of reclaims moves the stat above zero (5% and 95% average).
        for {set i 0} {$i < 200} {incr i} {
            r hsetex b:$i PX 100 FIELDS 1 f v
        }
        wait_for_condition 100 100 {
            [r hlen b:199] == 0
        } else {
            fail "Burst due fields were not reclaimed"
        }
        assert {[s expired_keys_with_volatile_items_stale_perc] > 0}
        r config set hz 10
        fields_loop_index_ok r
    }

    test {FIELDS loop: an early hashtable estimate does not hold back other due hashes} {
        # Finding 1 (round 1 review). A hashtable hash has a lower-bound estimate, so
        # its estimate can be early. Its fields are due in 3 to 6 s. 200 listpack
        # hashes are due in 100 ms and must all be reclaimed within 1.5 s, and the
        # hashtable hash's fields must not be reclaimed early.
        r flushall
        r config set hz 10
        r debug set-active-expire 1
        r config set hash-max-listpack-entries 2
        r hsetex h PX 3000 FIELDS 1 a 1
        r hsetex h PX 6000 FIELDS 2 b 2 c 3
        assert_equal hashtable [r object encoding h]
        r config set hash-max-listpack-entries 128
        for {set i 0} {$i < 200} {incr i} {
            r hsetex lp:$i PX 100 FIELDS 1 f v
        }
        wait_for_condition 15 100 {
            [count_existing lp: 200] == 0
        } else {
            fail "Due listpack hashes were held back by the hashtable estimate"
        }
        assert_equal 3 [r hlen h]
        fields_loop_index_ok r
    }

    test {FIELDS loop: CONFIG RESETSTAT clears the loop counters} {
        # P25. RESETSTAT must clear visited, requeued and fast_cycles, and the
        # expired_fields counter. Wait until every due field is gone first, so no
        # cycle can bump the counters between RESETSTAT and the reads.
        r flushall
        r config set hash-max-listpack-entries 128
        r debug set-active-expire 1
        for {set i 0} {$i < 20} {incr i} {
            r hsetex rs:$i PX 100 FIELDS 1 f v
        }
        wait_for_condition 100 100 {
            [count_existing rs: 20] == 0
        } else {
            fail "Due fields were not reclaimed"
        }
        assert {[dict get [fields_loop_stats r] visited] > 0}
        assert {[s expired_fields] > 0}
        r config resetstat
        set st [fields_loop_stats r]
        assert_equal 0 [dict get $st visited]
        assert_equal 0 [dict get $st requeued]
        assert_equal 0 [dict get $st fast_cycles]
        assert_equal 0 [s expired_fields]
        fields_loop_index_ok r
    }
}
