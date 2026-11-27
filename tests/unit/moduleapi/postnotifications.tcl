set testmodule [file normalize tests/modules/postnotifications.so]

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

            # xdel_victim has 200 fields, so it is a RAX set. It is due at about now+1 ms, so
            # the loop pops it first, reclaims 80 fields on its first visit, and holds it.
            set pairs {}
            set fields {}
            for {set i 0} {$i < 200} {incr i} {
                lappend pairs f$i v$i
                lappend fields f$i
            }
            r hset xdel_victim {*}$pairs
            r hpexpire xdel_victim 1 FIELDS 200 {*}$fields

            # A is due after the window end of xdel_victim's index bucket, so the hold is
            # taken before the post job of A runs.
            r hset hexpired_xdel_a f1 v1
            r hpexpire hexpired_xdel_a 8300 FIELDS 1 f1
            set before [postnotif_expired_fields]

            after 8500
            r debug set-active-expire 1

            wait_for_condition 200 50 {
                [r exists xdel_victim] == 0 && [r exists hexpired_xdel_a] == 0
            } else {
                fail "Post job did not delete xdel_victim, or hexpired_xdel_a was not reclaimed"
            }
            # 80 fields from xdel_victim on its first visit, and 1 from A. A +1 result means the
            # post job ran before the hold, and the held path was not reached.
            assert_equal [expr {$before + 81}] [postnotif_expired_fields]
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
