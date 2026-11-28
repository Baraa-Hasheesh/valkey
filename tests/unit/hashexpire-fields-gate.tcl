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

# Server-wide count of expired hash fields, from INFO stats.
proc hfe_gate_expired_fields {} {
    regexp {expired_fields:(\d+)} [r info stats] -> v
    return $v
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

    test {FIELDS gate: due hashes among 5000 far hashes in an open RAX window are reclaimed at their expiry} {
        r flushall
        r debug set-active-expire 1
        # Far more far-future hashes than key sampling visits in 2000 ms, so
        # only the index front can find the due ones in time.
        r deferred 1
        for {set i 0} {$i < 5000} {incr i} {
            r hsetex far:$i PX 86400000 FIELDS 1 f v
        }
        for {set i 0} {$i < 5000} {incr i} {
            r read
        }
        r deferred 0
        hfe_gate_align_to_window_start
        for {set i 0} {$i < 10} {incr i} {
            r hsetex due:$i PX 100 FIELDS 1 f v
        }
        set written [hfe_gate_now_ms]
        # Poll DBSIZE (it does not touch the due keys): a due hash is deleted
        # once its only field is reclaimed.
        set deadline [expr {[clock milliseconds] + 10000}]
        while {[r dbsize] != 5000 && [clock milliseconds] < $deadline} {
            after 10
        }
        set done [hfe_gate_now_ms]
        set left [expr {[r dbsize] - 5000}]
        if {$left != 0 || $done - $written > 2000} {
            fail "due fields reclaimed late: remaining=$left, reclaim delay=[expr {$done - $written}] ms from write"
        }
        assert_equal 1 [r hexists far:0 f]
        assert_equal 1 [r hexists far:4999 f]
    }

    test {FIELDS gate: a due field in a hashtable hash with a RAX field set is reclaimed at its expiry} {
        r flushall
        r debug set-active-expire 1
        set orig [lindex [r config get hash-max-listpack-entries] 1]
        r config set hash-max-listpack-entries 2
        # 200 fields with a 24 h TTL make the field set a RAX vset, and the
        # hashtable encoding (limit 2) keeps the hash out of the listpack path.
        set args [list h1 PX 86400000 FIELDS 200]
        for {set i 0} {$i < 200} {incr i} {
            lappend args f$i v
        }
        r hsetex {*}$args
        hfe_gate_align_to_window_start
        set before [hfe_gate_expired_fields]
        set written [hfe_gate_now_ms]
        r hsetex h1 PX 100 FIELDS 1 due v
        # HEXISTS would lazily expire the due field, so poll the stat instead.
        set deadline [expr {[clock milliseconds] + 10000}]
        while {[hfe_gate_expired_fields] == $before && [clock milliseconds] < $deadline} {
            after 10
        }
        set done [hfe_gate_now_ms]
        r config set hash-max-listpack-entries $orig
        if {[hfe_gate_expired_fields] == $before || $done - $written > 2000} {
            fail "due field in a hashtable hash reclaimed late: [expr {$done - $written}] ms from write"
        }
        assert_equal 200 [r hlen h1]
    }

    test {FIELDS gate: a hashtable hash with two close RAX field windows is filed at its earliest field expiry} {
        r flushall
        set orig [lindex [r config get hash-max-listpack-entries] 1]
        r config set hash-max-listpack-entries 2
        # Window start about 2 h ahead, so nothing expires during the test.
        set ws [expr {([hfe_gate_now_ms] / 8192 + 1000) * 8192}]
        # 128 fields in one 16 ms bin fill a RAX child that cannot split, so it
        # is a hashtable bucket keyed ws + 7008. One later field opens a second
        # bucket keyed ws + 8192, less than one window above the first.
        set args [list h1 PXAT [expr {$ws + 7000}] FIELDS 128]
        for {set i 0} {$i < 128} {incr i} {
            lappend args f$i v
        }
        r hsetex {*}$args
        r hsetex h1 PXAT [expr {$ws + 8100}] FIELDS 1 late v
        r config set hash-max-listpack-entries $orig
        assert_encoding hashtable h1
        # No entry of the second bucket is below the first bucket's key, so the
        # hash is filed under its earliest field expiry, not ws.
        assert_equal [r debug hfe-cache h1] [expr {$ws + 7000}]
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
        set stats0 [r debug hfe-fields-stats]
        # Two window lengths of idle time, with no due field.
        set start [hfe_gate_now_ms]
        wait_for_condition 1000 20 {
            [hfe_gate_now_ms] - $start >= 2 * 8192 + 500
        } else {
            fail "clock did not advance"
        }
        # No fast cycle ran and no hash was popped while nothing was due.
        assert_equal $stats0 [r debug hfe-fields-stats]
        assert_equal $before [s expired_fields]
        assert_equal 200 [r dbsize]
        assert_equal OK [r debug hfe-index-check]
    }

    test {FIELDS gate: a due field in a hashtable field-set child of more than 2048 entries is reclaimed within the straddle slack} {
        r flushall
        r debug set-active-expire 1
        hfe_gate_align_to_window_start
        set ws [expr {[hfe_gate_now_ms] & ~8191}]
        # 2100 fields in one 16 ms bin near the window end make a hashtable
        # child keyed ws + 8016 that cannot split, larger than
        # VSET_STRADDLE_WALK_MIN_SIZE (2048), so its walk is gated while the
        # window is open.
        set args [list h1 PXAT [expr {$ws + 8000}] FIELDS 2100]
        for {set i 0} {$i < 2100} {incr i} {
            lappend args f$i v
        }
        r hsetex {*}$args
        # An early field in the same window joins that child and becomes its
        # earliest entry. The window end is about 7000 ms after its expiry.
        set expiry [expr {$ws + 1000}]
        set before [hfe_gate_expired_fields]
        r hsetex h1 PXAT $expiry FIELDS 1 due v
        assert {[hfe_gate_now_ms] < $expiry}
        # Poll the stat (HEXISTS would lazily expire the field) until the due
        # field is reclaimed, up to 2000 ms past the window end.
        while {[hfe_gate_expired_fields] == $before && [hfe_gate_now_ms] < $ws + 8192 + 2000} {
            after 10
        }
        set lag [expr {[hfe_gate_now_ms] - $expiry}]
        if {$::verbose} { puts "straddle child reclaim lag: $lag ms" }
        # The child is walked once its earliest entry is overdue by
        # VSET_STRADDLE_WALK_SLACK (4096 ms), well before the window end.
        if {[hfe_gate_expired_fields] != $before + 1 || $lag > 4096 + 1000} {
            fail "due field in a >2048-entry hashtable child reclaimed late: expired=[expr {[hfe_gate_expired_fields] - $before}], lag=$lag ms after expiry, window end at [expr {$ws + 8016 - $expiry}] ms after expiry"
        }
        assert_equal 2100 [r hlen h1]
        assert_equal OK [r debug hfe-index-check]
    }
}
