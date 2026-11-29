set testmodule [file normalize tests/modules/postnotifications.so]

# Runs the postnotif.action test command. A server without it fails only the test that needs it.
proc postnotif_action {args} {
    if {[catch {r postnotif.action {*}$args} res]} {
        fail "postnotif.action is not available: $res"
    }
    return $res
}

# Current value of the expired_fields stat of the server "r" talks to.
proc postnotif_expired_fields {} {
    regexp {expired_fields:([0-9]+)} [r info stats] -> value
    return $value
}

tags "modules" {
    start_server {} {
        r module load $testmodule with_key_events

        test {Test write on post notification callback} {
            set repl [attach_to_replication_stream]

            r set string_x 1
            assert_equal {1} [r get string_changed{string_x}]
            assert_equal {1} [r get string_total]

            r set string_x 2
            assert_equal {2} [r get string_changed{string_x}]
            assert_equal {2} [r get string_total]

            # the {lpush before_overwritten string_x} is a post notification job registered when 'string_x' was overwritten
            assert_replication_stream $repl {
                {multi}
                {select *}
                {set string_x 1}
                {incr string_changed{string_x}}
                {incr string_total}
                {exec}
                {multi}
                {set string_x 2}
                {lpush before_overwritten string_x}
                {incr string_changed{string_x}}
                {incr string_total}
                {exec}
            }
            close_replication_stream $repl
        }

        test {Test write on post notification callback from module thread} {
            r flushall
            set repl [attach_to_replication_stream]

            assert_equal {OK} [r postnotification.async_set]
            assert_equal {1} [r get string_changed{string_x}]
            assert_equal {1} [r get string_total]

            assert_replication_stream $repl {
                {multi}
                {select *}
                {set string_x 1}
                {incr string_changed{string_x}}
                {incr string_total}
                {exec}
            }
            close_replication_stream $repl
        }

        test {Test active expire} {
            r flushall
            set repl [attach_to_replication_stream]

            r set x 1
            r pexpire x 10

            wait_for_condition 100 50 {
                [r keys expired] == {expired}
            } else {
                puts [r keys *]
                fail "Failed waiting for x to expired"
            }

            # the {lpush before_expired x} is a post notification job registered before 'x' got expired
            assert_replication_stream $repl {
                {select *}
                {set x 1}
                {pexpireat x *}
                {multi}
                {unlink x}
                {lpush before_expired x}
                {incr expired}
                {exec}
            }
            close_replication_stream $repl
        }

        test {Test lazy expire} {
            r flushall
            r DEBUG SET-ACTIVE-EXPIRE 0
            set repl [attach_to_replication_stream]

            r set x 1
            r pexpire x 1
            after 10
            assert_equal {} [r get x]

            # the {lpush before_expired x} is a post notification job registered before 'x' got expired
            assert_replication_stream $repl {
                {select *}
                {set x 1}
                {pexpireat x *}
                {multi}
                {unlink x}
                {lpush before_expired x}
                {incr expired}
                {exec}
            }
            close_replication_stream $repl
            r DEBUG SET-ACTIVE-EXPIRE 1
        } {OK} {needs:debug}

        test {Test lazy expire inside post job notification} {
            r flushall
            r DEBUG SET-ACTIVE-EXPIRE 0
            set repl [attach_to_replication_stream]

            r set x 1
            r pexpire x 1
            after 10
            assert_equal {OK} [r set read_x 1]

            # the {lpush before_expired x} is a post notification job registered before 'x' got expired
            assert_replication_stream $repl {
                {select *}
                {set x 1}
                {pexpireat x *}
                {multi}
                {set read_x 1}
                {unlink x}
                {lpush before_expired x}
                {incr expired}
                {exec}
            }
            close_replication_stream $repl
            r DEBUG SET-ACTIVE-EXPIRE 1
        } {OK} {needs:debug}

        test {Test nested keyspace notification} {
            r flushall
            set repl [attach_to_replication_stream]

            assert_equal {OK} [r set write_sync_write_sync_x 1]

            assert_replication_stream $repl {
                {multi}
                {select *}
                {set x 1}
                {set write_sync_x 1}
                {set write_sync_write_sync_x 1}
                {exec}
            }
            close_replication_stream $repl
        }

        test {Test active hash field expire when a post job deletes the key} {
            r flushall
            # f2 has no TTL, so the expired batch leaves the hash in place, and only the
            # post job deletes the key.
            r hset hexpired_del_x f1 v1 f2 v2
            r hpexpire hexpired_del_x 10 FIELDS 1 f1

            wait_for_condition 100 50 {
                [r exists hexpired_del_x] == 0
            } else {
                fail "Post job did not delete the key"
            }
            assert_equal OK [r debug hfe-index-check]
            assert_equal {PONG} [r ping]
        }

        test {Test active hash field expire when a post job replaces the key with a string} {
            r flushall
            # f2 has no TTL, so the expired batch leaves the hash in place, and only the
            # post job replaces the key with a string.
            r hset hexpired_set_x f1 v1 f2 v2
            r hpexpire hexpired_set_x 10 FIELDS 1 f1

            wait_for_condition 100 50 {
                [r type hexpired_set_x] eq {string}
            } else {
                fail "Post job did not replace the key with a string"
            }
            assert_equal {replaced} [r get hexpired_set_x]
            assert_equal OK [r debug hfe-index-check]
            assert_equal {PONG} [r ping]
        }

        test {Test active hash field expire when a post job deletes the key: no HDEL after the DEL} {
            r flushall
            set repl [attach_to_replication_stream]
            r hset hexpired_del_y f1 v1 f2 v2
            r hpexpire hexpired_del_y 10 FIELDS 1 f1

            wait_for_condition 100 50 {
                [r exists hexpired_del_y] == 0
            } else {
                fail "Post job did not delete the key"
            }
            # A marker write: nothing for the key may be propagated between the DEL and it.
            r set marker 1
            assert_replication_stream $repl {
                {select *}
                {hset hexpired_del_y f1 v1 f2 v2}
                {hpexpireat hexpired_del_y * FIELDS 1 f1}
                {multi}
                {hdel hexpired_del_y f1}
                {incr expired}
                {del hexpired_del_y}
                {lpush before_deleted hexpired_del_y}
                {exec}
                {set marker 1}
            }
            close_replication_stream $repl
        } {} {needs:repl}

        test {Test active hash field expire when a post job replaces the key with a string: no HDEL after the SET} {
            r flushall
            set repl [attach_to_replication_stream]
            r hset hexpired_set_y f1 v1 f2 v2
            r hpexpire hexpired_set_y 10 FIELDS 1 f1

            wait_for_condition 100 50 {
                [r type hexpired_set_y] eq {string}
            } else {
                fail "Post job did not replace the key with a string"
            }
            # A marker write: nothing for the key may be propagated between the SET and it.
            r set marker 1
            assert_replication_stream $repl {
                {select *}
                {hset hexpired_set_y f1 v1 f2 v2}
                {hpexpireat hexpired_set_y * FIELDS 1 f1}
                {multi}
                {hdel hexpired_set_y f1}
                {incr expired}
                {set hexpired_set_y replaced}
                {lpush before_overwritten hexpired_set_y}
                {exec}
                {set marker 1}
            }
            close_replication_stream $repl
        } {} {needs:repl}

        test {Test active hash field expire when a post job replaces the key with a raw string} {
            r flushall
            # f2 has no TTL, so the hash is not empty after the expired batch. With the raw
            # SET, dbSetValue swaps the value in place, so the key keeps its robj and its
            # type becomes string. The object type check after the post jobs must stop the
            # reclaim there.
            r hset hexpired_raw_x f1 v1 f2 v2
            r hpexpire hexpired_raw_x 10 FIELDS 1 f1

            wait_for_condition 100 50 {
                [r type hexpired_raw_x] eq {string}
            } else {
                fail "Post job did not replace the hash with a raw string"
            }
            assert_equal {199} [r strlen hexpired_raw_x]
            assert_equal OK [r debug hfe-index-check]
            assert_equal {PONG} [r ping]
        }

        test {Test active hash field expire: a post job deletes a hash the expire loop holds} {
            r flushall
            r del xdel_victim hexpired_xdel_a
            # Active expire is off while the layout is built, so nothing is reclaimed early.
            r debug set-active-expire 0
            r config set active-expire-effort 10

            # Absolute times (HPEXPIREAT), so the write speed does not move the order. Each group
            # is in its own index window (8192 ms, and entries inside one window are not sorted):
            #   base        the victim's 80 early fields
            #   base+9000   1100 filler hashes, one field each
            #   base+18000  the victim's 120 late fields
            #   base+27000  hexpired_xdel_a, one field
            # The loop pops up to 1024 due hashes per call, in index order. The first batch is
            # the victim and 1023 fillers, so A is in the second batch. The victim's first visit
            # reclaims its 80 early fields. A's post job deletes the victim after A's visit.
            # With the hold, the victim is not visited again before A. Without the hold, the
            # victim (re-inserted at base+18000, before A at base+27000) is popped again in the
            # second batch, reclaims 80 more late fields before A, and the count below is wrong.
            set base [expr {[clock milliseconds] + 3000}]
            set pairs {}
            set early {}
            set late {}
            for {set i 0} {$i < 200} {incr i} {
                lappend pairs f$i v$i
                if {$i < 80} {lappend early f$i} else {lappend late f$i}
            }
            r hset xdel_victim {*}$pairs
            r hpexpireat xdel_victim $base FIELDS 80 {*}$early

            set wr [valkey_deferring_client]
            for {set i 0} {$i < 1100} {incr i} {
                $wr hset filler:$i f v
                $wr hpexpireat filler:$i [expr {$base + 9000}] FIELDS 1 f
            }
            for {set i 0} {$i < 2200} {incr i} {
                $wr read
            }
            $wr close

            r hpexpireat xdel_victim [expr {$base + 18000}] FIELDS 120 {*}$late
            r hset hexpired_xdel_a f1 v1
            r hpexpireat hexpired_xdel_a [expr {$base + 27000}] FIELDS 1 f1
            set before [postnotif_expired_fields]

            wait_for_condition 800 50 {
                [clock milliseconds] > $base + 27100
            } else {
                fail "Clock did not pass the field deadlines"
            }
            # Enable active expiry and keep the server busy past the next serverCron in the same
            # EXEC, so the pass is a serverCron slow cycle. A fast cycle (beforeSleep, 1000 us)
            # cannot visit 1100 fillers before the time cap, and the cap re-inserts the held victim
            # before A, which hides the hold.
            set cap_before [s expired_time_cap_reached_count]
            r multi
            r debug set-active-expire 1
            r debug sleep 0.2
            r exec

            wait_for_condition 300 50 {
                [r exists xdel_victim] == 0 && [r exists hexpired_xdel_a] == 0 && [llength [r keys filler:*]] == 0
            } else {
                fail "Post job did not delete xdel_victim, or hexpired_xdel_a or the fillers were not reclaimed: victim [r exists xdel_victim] a [r exists hexpired_xdel_a] fillers [llength [r keys filler:*]] cap [s expired_time_cap_reached_count] stats [postnotif_expired_fields]"
            }
            r config set active-expire-effort 1
            # 1100 filler fields, 80 from xdel_victim on its first visit, and 1 from A. More than
            # 80 from the victim means it was visited again before A.
            # Under valgrind the pass can hit the time cap, which re-inserts the held victim before A
            # (see the layout note above), so the exact count does not hold. The hold is then checked
            # only on a normal build. The victim, A and the fillers are still reclaimed, and the count
            # is bounded: at least the first visit, and at most the whole victim plus the fillers and A.
            if {$::valgrind && [s expired_time_cap_reached_count] != $cap_before} {
                assert_range [postnotif_expired_fields] [expr {$before + 1100 + 81}] [expr {$before + 1100 + 201}] "cap [s expired_time_cap_reached_count] visited [s expired_fields]"
                puts "Time cap hit under valgrind, exact visit count not checked"
            } else {
                assert_equal [expr {$before + 1100 + 81}] [postnotif_expired_fields] "cap [s expired_time_cap_reached_count] visited [s expired_fields]"
            }
            assert_equal OK [r debug hfe-index-check]
            assert_equal {PONG} [r ping]
        }

        test {Test active hash field expire: SWAPDB from a post job while a hash is held} {
            # Uses postnotif.action <trigger-key> swapdb. The big hash is due in an earlier window,
            # so it is popped first and held after its 80-field visit. The trigger is due in a later
            # window, so its post job (SWAPDB 0 9) runs while the big hash is held.
            r flushall
            # The runtest client starts in db 9, so select db 0 explicitly before writing.
            r select 0
            # Checked before any setting changes, so a server without postnotif.action leaves the expire state as it was.
            assert_equal OK [postnotif_action hexpired_act_swap swapdb]
            r debug set-active-expire 0
            r config set active-expire-effort 10
            set base [expr {[clock milliseconds] + 3000}]
            set pairs {}
            set names {}
            for {set i 0} {$i < 200} {incr i} {
                lappend pairs f$i v$i
                lappend names f$i
            }
            # "keep" has no TTL, so the hash survives the reclaim and HLEN in db 9 is 1 afterwards.
            r hset hexpired_act_big {*}$pairs keep 1
            r hpexpireat hexpired_act_big $base FIELDS 200 {*}$names
            # Marker in db 0 (selected above). SWAPDB 0 9 moves it to db 9, which proves the swap ran.
            r set swap_marker 1
            r hset hexpired_act_swap f1 v1
            r hpexpireat hexpired_act_swap [expr {$base + 9000}] FIELDS 1 f1

            wait_for_condition 800 50 {
                [clock milliseconds] > $base + 9100
            } else {
                fail "Clock did not pass the field deadlines"
            }
            r multi
            r debug set-active-expire 1
            r debug sleep 0.2
            r exec

            # After the swap, the moved hash and the marker are in db 9 and db 0 is empty.
            r select 9
            wait_for_condition 300 50 {
                [r hlen hexpired_act_big] == 1
            } else {
                fail "The held hash was not reclaimed to its non-volatile field in db 9 after SWAPDB: hlen [r hlen hexpired_act_big] exists marker [r exists swap_marker]"
            }
            assert_equal 1 [r hexists hexpired_act_big keep]
            assert_equal 1 [r exists swap_marker]
            catch {r debug hfe-index-check} res
            assert_equal OK $res
            r select 0
            assert_equal 0 [r exists hexpired_act_big]
            assert_equal 0 [r exists swap_marker]
            catch {r debug hfe-index-check} res
            assert_equal OK $res
            assert_equal {PONG} [r ping]
            r select 9
        }

        foreach mode {sync async} {
            test "Test active hash field expire: FLUSHALL $mode from a post job emits no hexpired for the popped hashes" {
                r flushall
                r config set notify-keyspace-events Ex
                r debug set-active-expire 0
                set trig [expr {$mode eq "sync" ? "hexpired_flush_t" : "hexpired_flusha_t"}]
                # The trigger is due in an earlier index window (8192 ms) than the victims, so it
                # is popped first, and the victims of its batch are popped before its post job
                # runs FLUSHALL. The pass must then drop them, not reclaim or notify them.
                set base [expr {[clock milliseconds] + 1000}]
                r hset $trig f1 v1 keep 1
                r hpexpireat $trig $base FIELDS 1 f1
                for {set i 0} {$i < 50} {incr i} {
                    r hset victim:$i f1 v1 keep 1
                    r hpexpireat victim:$i [expr {$base + 9000}] FIELDS 1 f1
                }
                set rd [valkey_deferring_client]
                $rd psubscribe __keyevent@*__:hexpired
                $rd read
                set before [postnotif_expired_fields]
                wait_for_condition 400 50 {
                    [clock milliseconds] > $base + 9100
                } else {
                    fail "Clock did not pass the field deadlines"
                }
                r debug set-active-expire 1
                assert_equal "pmessage __keyevent@*__:hexpired __keyevent@9__:hexpired $trig" [$rd read]
                # The post job ran inside the pass that sent the trigger's event, so an event for a
                # victim would be read before the canary's.
                r hset canary f v
                r hpexpire canary 10 FIELDS 1 f
                assert_equal {pmessage __keyevent@*__:hexpired __keyevent@9__:hexpired canary} [$rd read]
                assert_equal 0 [r exists $trig]
                assert_equal {} [r keys victim:*]
                assert_equal [expr {$before + 2}] [postnotif_expired_fields]
                assert_equal OK [r debug hfe-index-check]
                $rd close
                r config set notify-keyspace-events ""
            }
        }

        test {Test active hash field expire: a post job HSETs a held hash in the same pass, and the pass is bounded} {
            # Uses postnotif.action <trigger-key> hset <target-key>. The target is the held hash (200
            # due fields, held after its first 80). The trigger is due in a later window. The post job's
            # HSET re-indexes the held hash, so it may be visited again in the pass. The test asserts the
            # bound (at most one visit per 80 due fields, plus one), not the hold.
            r flushall
            assert_equal OK [postnotif_action hexpired_act_hset hset hexpired_act_big]
            r debug set-active-expire 0
            r config set active-expire-effort 10
            set base [expr {[clock milliseconds] + 3000}]
            set pairs {}
            set names {}
            for {set i 0} {$i < 200} {incr i} {
                lappend pairs f$i v$i
                lappend names f$i
            }
            r hset hexpired_act_big {*}$pairs
            r hpexpireat hexpired_act_big $base FIELDS 200 {*}$names
            r hset hexpired_act_hset f1 v1
            r hpexpireat hexpired_act_hset [expr {$base + 9000}] FIELDS 1 f1
            set visits_before [dict get [r debug hfe-fields-stats] visited]

            wait_for_condition 800 50 {
                [clock milliseconds] > $base + 9100
            } else {
                fail "Clock did not pass the field deadlines"
            }
            r multi
            r debug set-active-expire 1
            r debug sleep 0.2
            r exec

            wait_for_condition 300 50 {
                [r hlen hexpired_act_big] == 1 && [r exists hexpired_act_hset] == 0
            } else {
                fail "Due fields of the held hash were not reclaimed after the HSET from the post job"
            }
            assert_equal 1 [r hexists hexpired_act_big f_post]
            # Trigger: 1 visit. Big: ceil(200/80) = 3 visits, plus at most one re-visit from the HSET.
            set visits [expr {[dict get [r debug hfe-fields-stats] visited] - $visits_before}]
            assert {$visits <= 1 + 3 + 1}
            assert_equal OK [r debug hfe-index-check]
            assert_equal {PONG} [r ping]
        }

        test {Test active hash field expire: a post job HSETs the popped hash itself, and the pass is bounded} {
            # Uses postnotif.action <trigger-key> hset (target defaults to the trigger). The popped hash
            # is its own trigger: its first visit reclaims 80 fields, and the post job HSETs it while it is held.
            r flushall
            assert_equal OK [postnotif_action hexpired_act_self hset]
            r debug set-active-expire 0
            r config set active-expire-effort 10
            set base [expr {[clock milliseconds] + 3000}]
            set pairs {}
            set names {}
            for {set i 0} {$i < 200} {incr i} {
                lappend pairs f$i v$i
                lappend names f$i
            }
            r hset hexpired_act_self {*}$pairs
            r hpexpireat hexpired_act_self $base FIELDS 200 {*}$names
            set visits_before [dict get [r debug hfe-fields-stats] visited]

            wait_for_condition 800 50 {
                [clock milliseconds] > $base + 100
            } else {
                fail "Clock did not pass the field deadlines"
            }
            r multi
            r debug set-active-expire 1
            r debug sleep 0.2
            r exec

            wait_for_condition 300 50 {
                [r hlen hexpired_act_self] == 1
            } else {
                fail "Due fields of the popped hash were not reclaimed after its own HSET from the post job"
            }
            assert_equal 1 [r hexists hexpired_act_self f_post]
            # 200 due fields take 3 visits of 80, plus at most one re-visit from the HSET.
            set visits [expr {[dict get [r debug hfe-fields-stats] visited] - $visits_before}]
            assert {$visits <= 3 + 1}
            assert_equal OK [r debug hfe-index-check]
            assert_equal {PONG} [r ping]
        }

        test {Test active hash field expire: a post job replaces the popped hash with a new volatile hash} {
            r flushall
            r del xrep_done
            r hset hexpired_xrep_h keep0 v0 f0 v0
            r hpexpire hexpired_xrep_h 100 FIELDS 1 f0
            set before [postnotif_expired_fields]

            wait_for_condition 100 50 {
                [r exists xrep_done] == 1
            } else {
                fail "Post job did not replace hexpired_xrep_h"
            }
            assert_equal hash [r type hexpired_xrep_h]
            assert_equal 1 [r hexists hexpired_xrep_h keep]
            assert_equal 1 [r hexists hexpired_xrep_h newf]
            assert_equal OK [r debug hfe-index-check]

            # HLEN counts fields that are not reclaimed yet. Reads skip expired fields without
            # deleting them, so only HLEN shows that newf was reclaimed through the index.
            wait_for_condition 100 50 {
                [r hlen hexpired_xrep_h] == 1
            } else {
                fail "newf was not reclaimed through the index"
            }
            assert_equal hash [r type hexpired_xrep_h]
            assert_equal 1 [r hexists hexpired_xrep_h keep]
            # The post job ran once: a second hexpired for newf finds xrep_done set.
            assert_equal 1 [r exists xrep_done]
            # f0 is reclaimed first, then newf.
            assert_equal [expr {$before + 2}] [postnotif_expired_fields]
            assert_equal OK [r debug hfe-index-check]
            assert_equal {PONG} [r ping]
        }

        test {Test eviction} {
            r flushall
            set repl [attach_to_replication_stream]
            r set x 1
            r config set maxmemory-policy allkeys-random
            r config set maxmemory 1

            assert_error {OOM *} {r set y 1}

            # the {lpush before_evicted x} is a post notification job registered before 'x' got evicted
            assert_replication_stream $repl {
                {select *}
                {set x 1}
                {multi}
                {unlink x}
                {lpush before_evicted x}
                {incr evicted}
                {exec}
            }
            close_replication_stream $repl
        } {} {needs:config-maxmemory}
    }
}

set testmodule2 [file normalize tests/modules/keyspace_events.so]

tags "modules" {
    start_server {} {
        r module load $testmodule with_key_events
        r module load $testmodule2
        test {Test write on post notification callback} {
            set repl [attach_to_replication_stream]

            r set string_x 1
            assert_equal {1} [r get string_changed{string_x}]
            assert_equal {1} [r get string_total]

            r set string_x 2
            assert_equal {2} [r get string_changed{string_x}]
            assert_equal {2} [r get string_total]

            r set string1_x 1
            assert_equal {1} [r get string_changed{string1_x}]
            assert_equal {3} [r get string_total]

            # the {lpush before_overwritten string_x} is a post notification job registered before 'string_x' got overwritten
            assert_replication_stream $repl {
                {multi}
                {select *}
                {set string_x 1}
                {incr string_changed{string_x}}
                {incr string_total}
                {exec}
                {multi}
                {set string_x 2}
                {lpush before_overwritten string_x}
                {incr string_changed{string_x}}
                {incr string_total}
                {exec}
                {multi}
                {set string1_x 1}
                {incr string_changed{string1_x}}
                {incr string_total}
                {exec}
            }
            close_replication_stream $repl
        }
    }
}

tags "modules external:skip" {
    start_server {overrides {save {} forkless-infrastructure-enabled yes forkless-policy prefer-forkless}} {
        r module load $testmodule handle-forkless

        test {Test active hash field expire: a hash a post job puts in use during a forkless save is requeued} {
            # The trigger and the victim are due in one batch, the trigger first. The trigger's post job
            # HSETs the victim. During a forkless save that write expedites the victim, which puts it in
            # use until the save thread writes it, and the HSET fails with -INUSE. The pass must then
            # requeue the victim instead of reclaiming its fields in place.
            r flushall
            # The filler keys sit in db 0 and the hashes in db 9 (this client's db). A save walks the databases in
            # order, so for the whole save the hashes are neither written nor among the keys it already holds in
            # flight. Without that, a hash in the first batch of a dict would be in use at the first pass, requeued
            # for a second, and the victim could be written by then, which the test would see as a post job HSET
            # that was not refused.
            r select 0
            r debug populate 10000 filler 10
            r select 9
            assert_equal OK [postnotif_action hexpired_fk_trig hset hexpired_fk_victim]
            r debug set-active-expire 0
            set base [expr {[clock milliseconds] + 1000}]
            r hset hexpired_fk_trig f v keep k
            r hpexpireat hexpired_fk_trig $base FIELDS 1 f
            r hset hexpired_fk_victim f v keep k
            r hpexpireat hexpired_fk_victim [expr {$base + 500}] FIELDS 1 f
            wait_for_condition 100 50 {
                [clock milliseconds] > $base + 600
            } else {
                fail "Clock did not pass the field deadlines"
            }
            set requeued_before [dict get [r debug hfe-fields-stats] requeued]

            # About 10s of iteration over the 10000 filler keys.
            r config set rdb-key-save-delay 1000
            r bgsave
            assert_equal 1 [s rdb_bgsave_in_progress]
            assert_equal forkless [s rdb_current_bgsave_type]
            r debug set-active-expire 1

            wait_for_condition 100 20 {
                [r hlen hexpired_fk_trig] == 1
            } else {
                fail "The trigger's due field was not reclaimed"
            }
            # The post job's HSET was refused: the victim was in use.
            assert_equal 0 [r hexists hexpired_fk_victim f_post]
            set requeued [expr {[dict get [r debug hfe-fields-stats] requeued] - $requeued_before}]
            assert {$requeued >= 1}
            assert_equal 1 [s rdb_bgsave_in_progress]

            # Once the save is done the victim is no longer in use, and its due field is reclaimed.
            r config set rdb-key-save-delay 0
            waitForBgsave r
            wait_for_condition 100 50 {
                [r hlen hexpired_fk_victim] == 1
            } else {
                fail "The victim's due field was not reclaimed after the save"
            }
            assert_equal OK [r debug hfe-index-check]
        }
    }
}
