# FIELDS gate with a RAX-encoded DB index. The index front bucket is keyed by
# its window end (8192 ms wide), so a due hash in a window that is still open
# must be reclaimed at its own expiry, not at the window end (R4, R17, R18, R19).

# Hashes with a far-future field. More than VOLATILESET_VECTOR_BUCKET_MAX_SIZE
# (127) of them turn the DB index's vector bucket into a RAX, so the front
# bucket is a window key.
proc hfe_gate_fill_far {n} {
    for {set i 0} {$i < $n} {incr i} {
        r hsetex far:$i PX 86400000 FIELDS 1 f v
    }
}

# Server clock in ms, from the server's own TIME reply.
proc hfe_gate_now_ms {} {
    set t [r time]
    return [expr {[lindex $t 0] * 1000 + [lindex $t 1] / 1000}]
}

# Wait until the server clock is at the start of an 8192 ms window.
proc hfe_gate_align_to_window_start {} {
    set deadline [expr {[clock milliseconds] + 10000}]
    while 1 {
        if {[hfe_gate_now_ms] % 8192 < 200} break
        assert {[clock milliseconds] < $deadline}
        after 5
    }
}

# Number of hashes under prefix:0..n-1 that still hold a field.
proc hfe_gate_fields_left {prefix n} {
    set left 0
    for {set i 0} {$i < $n} {incr i} {
        incr left [r hlen $prefix:$i]
    }
    return $left
}

# Number of due hashes that still hold their field.
proc hfe_gate_due_left {n} {
    set left 0
    for {set i 0} {$i < $n} {incr i} {
        incr left [r hlen due:$i]
    }
    return $left
}

start_server {tags {"hashexpire external:skip"}} {
    test {FIELDS gate: due hashes in an open RAX window are reclaimed at their expiry} {
        r flushall
        r debug set-active-expire 1
        hfe_gate_fill_far 200
        hfe_gate_align_to_window_start
        for {set i 0} {$i < 10} {incr i} {
            r hsetex due:$i PX 100 FIELDS 1 f v
        }
        set written [hfe_gate_now_ms]
        set window_end [expr {($written & ~8191) + 8192}]
        # Poll for the reclaim, up to 10 s, and record when it finished.
        set deadline [expr {[clock milliseconds] + 10000}]
        while {[hfe_gate_due_left 10] != 0 && [clock milliseconds] < $deadline} {
            after 10
        }
        set done [hfe_gate_now_ms]
        set left [hfe_gate_due_left 10]
        # Reclaim must finish within 2000 ms of the write (the expiry is 100 ms after it).
        if {$left != 0 || $done - $written > 2000} {
            fail "due fields reclaimed late: remaining=$left, reclaim delay=[expr {$done - $written}] ms from write, window end at [expr {$window_end - $written}] ms from write"
        }
        assert_equal 200 [r dbsize]
        assert_equal 1 [r hexists far:0 f]
        assert_equal 1 [r hexists far:199 f]
        assert_equal OK [r debug hfe-index-check]
    }

    test {FIELDS gate: a field with +3000 ms stays until about its expiry in the same window} {
        r flushall
        r debug set-active-expire 1
        hfe_gate_fill_far 200
        hfe_gate_align_to_window_start
        for {set i 0} {$i < 10} {incr i} {
            r hsetex due:$i PX 100 FIELDS 1 f v
        }
        set early_at [hfe_gate_now_ms]
        r hsetex early:0 PX 3000 FIELDS 1 f v
        # The field's expiry is at least early_at + 3000. Until early_at + 2500
        # it must not be reclaimed.
        while {[hfe_gate_now_ms] < $early_at + 2500} {
            assert_equal 1 [r hlen early:0]
            after 20
        }
        # It must be reclaimed soon after its expiry.
        wait_for_condition 40 100 {
            [r hlen early:0] == 0
        } else {
            fail "early field was not reclaimed within about 2000 ms of its expiry"
        }
        wait_for_condition 20 100 {
            [hfe_gate_due_left 10] == 0
        } else {
            fail "due fields were not reclaimed at their expiry"
        }
        assert_equal OK [r debug hfe-index-check]
    }

    test {FIELDS gate: straddling hashtable front: nothing reclaimed early} {
        r flushall
        r debug set-active-expire 1
        hfe_gate_fill_far 200
        hfe_gate_align_to_window_start
        set ws [expr {[hfe_gate_now_ms] & ~8191}]
        # 300 hashes with one field each, all at the same absolute expiry in
        # the open window. They share one 16 ms bin, so the bucket child is a
        # hashtable and cannot be split.
        set expiry [expr {$ws + 7000}]
        r deferred 1
        for {set i 0} {$i < 300} {incr i} {
            r hsetex ht:$i PXAT $expiry FIELDS 1 f v
        }
        for {set i 0} {$i < 300} {incr i} {
            r read
        }
        r deferred 0
        assert {[hfe_gate_now_ms] < $ws + 6800}
        set before [s expired_fields]
        # No early reclaim: until window start + 6800 (200 ms before expiry),
        # no hash field may move.
        while {[hfe_gate_now_ms] < $ws + 6800} {
            assert_equal $before [s expired_fields]
            assert_equal 300 [hfe_gate_fields_left ht 300]
            after 100
        }
        # Once due, every field is gone within 2000 ms of its expiry.
        set deadline [expr {$expiry + 2000}]
        while {[hfe_gate_fields_left ht 300] != 0 && [hfe_gate_now_ms] < $deadline} {
            after 20
        }
        set left [hfe_gate_fields_left ht 300]
        set done [hfe_gate_now_ms]
        if {$left != 0 || $done - $expiry > 2000} {
            fail "due fields in straddling hashtable front not reclaimed in time: remaining=$left, reclaim delay=[expr {$done - $expiry}] ms after expiry"
        }
        assert_equal 200 [r dbsize]
        assert_equal OK [r debug hfe-index-check]
    }

    test {FIELDS gate: an idle RAX index with only future fields visits no hash} {
        r flushall
        r debug set-active-expire 1
        hfe_gate_fill_far 200
        set before [s expired_fields]
        set user0 [s used_cpu_user]
        set sys0 [s used_cpu_sys]
        # Two window lengths of idle time, with no due field.
        set start [hfe_gate_now_ms]
        wait_for_condition 1000 20 {
            [hfe_gate_now_ms] - $start >= 2 * 8192 + 500
        } else {
            fail "clock did not advance"
        }
        # Logged only, for the cost note. Not an assertion.
        puts [format "idle RAX gate cpu over %d ms: user %.3f s, sys %.3f s" [expr {[hfe_gate_now_ms] - $start}] [expr {[s used_cpu_user] - $user0}] [expr {[s used_cpu_sys] - $sys0}]]
        assert_equal $before [s expired_fields]
        assert_equal 200 [r dbsize]
        assert_equal OK [r debug hfe-index-check]
    }
}
