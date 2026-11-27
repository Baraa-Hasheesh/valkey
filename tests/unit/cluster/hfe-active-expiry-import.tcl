# FIELDS active expiry and an importing slot. A hash with a due field is migrated
# to the target while the import is held open. The target's FIELDS loop must not
# reclaim the field during the import (it re-queues the hash), and must reclaim it
# after the import completes. Uses the existing PREVENT-PAUSE debug hold, so no
# C code is needed beyond DEBUG HFE-FIELDS-STATS and DEBUG HFE-CACHE.

proc hfe_exp_slot_contains {slot_ranges slot} {
    foreach slot_range [split $slot_ranges " "] {
        lassign [split $slot_range -] start end
        if {$end == {}} {set end $start}
        if {$slot >= $start && $slot <= $end} {
            return 1
        }
    }
    return 0
}

# Index of the primary that serves the slot.
proc hfe_exp_slot_owner {slot} {
    for {set i 0} {$i < [llength $::servers]} {incr i} {
        set my_id [R $i CLUSTER MYID]
        foreach n [get_cluster_nodes $i] {
            if {[dict get $n id] eq $my_id && [hfe_exp_slot_contains [dict get $n slots] $slot]} {
                return $i
            }
        }
    }
    fail "No node owns slot $slot"
}

proc hfe_exp_migration_by_name {node_idx name} {
    foreach migration [R $node_idx CLUSTER GETSLOTMIGRATIONS] {
        if {[dict get $migration name] eq $name} {
            return $migration
        }
    }
    return ""
}

proc hfe_exp_wait_state {node_idx jobname state} {
    wait_for_condition 200 50 {
        [hfe_exp_migration_by_name $node_idx $jobname] ne "" &&
        [dict get [hfe_exp_migration_by_name $node_idx $jobname] state] eq $state
    } else {
        fail "Migration $jobname on node $node_idx did not reach $state"
    }
}

proc hfe_exp_fields_stats {node_idx} {
    if {[catch {R $node_idx debug hfe-fields-stats} res]} {
        fail "DEBUG HFE-FIELDS-STATS is not available: $res"
    }
    return $res
}

# An importing slot is served only after ASKING on the same connection. Before the
# target has registered the import, the command gets MOVED. Reply -1 then, so
# the caller's wait_for_condition retries instead of failing.
proc hfe_exp_import_hlen {node_idx key} {
    if {[catch {
        R $node_idx ASKING
        R $node_idx HLEN $key
    } res]} {
        return -1
    }
    return $res
}

proc hfe_exp_set_prevent_pause {value} {
    for {set i 0} {$i < [llength $::servers]} {incr i} {
        assert_match "OK" [R $i DEBUG SLOTMIGRATION PREVENT-PAUSE $value]
    }
}

# DEBUG HFE-INDEX-CHECK as a failure, not an exception: an error reply fails only this
# test, and the rest of the file still runs.
proc hfe_exp_index_ok {node when} {
    if {[catch {R $node debug hfe-index-check} res]} {
        fail "HFE-INDEX-CHECK on node $node $when: $res"
    }
    assert_equal OK $res
}

# A failing test must not leave the hold or the migration open. Both tests use the
# same {t} hash tag, so the same slot, and the next test would fail with "already
# migrating" and cascade. Release the hold and cancel the job, then wait for it to go.
proc hfe_exp_cleanup {src} {
    catch {hfe_exp_set_prevent_pause 0}
    catch {R $src CLUSTER CANCELSLOTMIGRATIONS}
    catch {
        wait_for_condition 100 50 {
            [llength [R $src CLUSTER GETSLOTMIGRATIONS]] == 0
        } else {
            fail "cleanup: migration still open on node $src"
        }
    }
}

start_cluster 2 0 {tags {external:skip cluster}} {
    test "FIELDS loop: a due field is not reclaimed during an import and is reclaimed after it" {
        set key "{t}hfe-import"
        set slot [R 0 CLUSTER KEYSLOT $key]
        set src [hfe_exp_slot_owner $slot]
        set tgt [expr {1 - $src}]
        set tgt_id [R $tgt CLUSTER MYID]
        set due [expr {[clock milliseconds] + 3000}]

        set rc [catch {
            # The source does not reclaim, so the field can reach the target only
            # through the migration. Its HDEL must not be sent into the import.
            R $src DEBUG SET-ACTIVE-EXPIRE 0
            R $tgt DEBUG SET-ACTIVE-EXPIRE 1
            R $tgt config set hash-max-listpack-entries 128
            R $src config set hash-max-listpack-entries 128
            R $src del $key
            R $src hsetex $key PX 3000 FIELDS 1 due v
            R $src hsetex $key PX 600000 FIELDS 1 far v
            assert_equal 2 [R $src HLEN $key]
            assert_equal OK [R $src debug hfe-index-check]

            hfe_exp_set_prevent_pause 1
            R $src CLUSTER MIGRATESLOTS SLOTSRANGE $slot $slot NODE $tgt_id
            wait_for_condition 100 50 {
                [llength [R $src CLUSTER GETSLOTMIGRATIONS]] > 0
            } else {
                fail "Migration job was not registered on the source"
            }
            set jobname [dict get [lindex [R $src CLUSTER GETSLOTMIGRATIONS] 0] name]
            hfe_exp_wait_state $src $jobname waiting-to-pause

            # The target's keys in the importing slot are not reachable through keyed
            # commands (MOVED), so the import is observed through DEBUG only. The
            # hash has reached the target when the target's FIELDS loop requeues it.
            set requeued_before [dict get [hfe_exp_fields_stats $tgt] requeued]
            wait_for_condition 100 50 {
                [dict get [hfe_exp_fields_stats $tgt] requeued] > $requeued_before
            } else {
                fail "The due hash was not re-queued by the target during the import"
            }

            # The re-queue time is now plus ACTIVE_EXPIRE_REQUEUE_MS (1000 ms). The
            # cache is after the due time, since the pop happened at or after it.
            set cache [R $tgt debug hfe-cache $key]
            assert {$cache > $due}
            assert {$cache <= [clock milliseconds] + 1000 + 5000}

            # The source's index must stay consistent while the job is held open.
            assert_equal OK [R $src debug hfe-index-check]

            # Release the import. The job must complete, and the field must then be
            # reclaimed on the target, which now serves the slot without ASKING.
            hfe_exp_set_prevent_pause 0
            hfe_exp_wait_state $src $jobname success
            wait_for_condition 200 50 {
                [R $tgt HLEN $key] == 1
            } else {
                fail "Due field was not reclaimed on the target after the import"
            }
            assert_equal 0 [R $tgt hexists $key due]
            assert_equal 1 [R $tgt hexists $key far]
            assert_equal OK [R $tgt debug hfe-index-check]
        } err]
        if {$rc} {
            hfe_exp_cleanup $src
            error $err
        }
    }

    test "FIELDS loop: a write with no expiry to a requeued listpack hash keeps the index check OK" {
        # Scenario 7 (requeue, write with hint NONE). The hash is a listpack with one due
        # volatile field and one plain field. Its slot is importing to the target, and the
        # target's FIELDS loop requeues it at now + ACTIVE_EXPIRE_REQUEUE_MS, so its cache is
        # later than its earliest field expiry. The source still owns the slot during the
        # held import, so the HSET of the plain field (no expiry) is made on the source and
        # streamed into the import. The target's write helper then runs on the requeued hash.
        # Under enable-debug-assert it must not abort, and HFE-INDEX-CHECK must stay OK.
        # The target is not read through keyed commands while the slot is importing (MOVED).
        set key "{t}hfe-import-write"
        set slot [R 0 CLUSTER KEYSLOT $key]
        set src [hfe_exp_slot_owner $slot]
        set tgt [expr {1 - $src}]
        set tgt_id [R $tgt CLUSTER MYID]
        set due [expr {[clock milliseconds] + 3000}]

        set rc [catch {
            R $src DEBUG SET-ACTIVE-EXPIRE 0
            R $tgt DEBUG SET-ACTIVE-EXPIRE 1
            R $tgt config set hash-max-listpack-entries 128
            R $src config set hash-max-listpack-entries 128
            R $src del $key
            R $src hsetex $key PX 3000 FIELDS 1 due v
            R $src hset $key plain v1
            assert_equal 2 [R $src HLEN $key]
            assert_equal listpack [R $src object encoding $key]

            hfe_exp_set_prevent_pause 1
            R $src CLUSTER MIGRATESLOTS SLOTSRANGE $slot $slot NODE $tgt_id
            wait_for_condition 100 50 {
                [llength [R $src CLUSTER GETSLOTMIGRATIONS]] > 0
            } else {
                fail "Migration job was not registered on the source"
            }
            set jobname [dict get [lindex [R $src CLUSTER GETSLOTMIGRATIONS] 0] name]
            hfe_exp_wait_state $src $jobname waiting-to-pause

            # Wait for the target to requeue the hash (the due field is past its time).
            set requeued_before [dict get [hfe_exp_fields_stats $tgt] requeued]
            wait_for_condition 100 50 {
                [dict get [hfe_exp_fields_stats $tgt] requeued] > $requeued_before
            } else {
                fail "The due listpack hash was not re-queued by the target during the import"
            }

            # The write goes through the source, which still owns the slot.
            assert_equal 0 [R $src HSET $key plain v2]

            # The streamed write lands on the target's requeued hash. Wait for the target
            # to requeue it once more, which shows the hash is still requeued after the write.
            set requeued_after_write [dict get [hfe_exp_fields_stats $tgt] requeued]
            wait_for_condition 100 50 {
                [dict get [hfe_exp_fields_stats $tgt] requeued] > $requeued_after_write
            } else {
                fail "The due listpack hash was not re-queued again after the streamed write"
            }

            # No abort on the target (PING), the index check is OK, and the cache is
            # still later than the due time.
            assert_equal PONG [R $tgt PING]
            hfe_exp_index_ok $tgt "after the streamed write to the requeued hash"
            assert {[R $tgt debug hfe-cache $key] > $due}

            # Release the import, then the due field is reclaimed on the target.
            hfe_exp_set_prevent_pause 0
            hfe_exp_wait_state $src $jobname success
            wait_for_condition 200 50 {
                [R $tgt HLEN $key] == 1
            } else {
                fail "Due field was not reclaimed on the target after the import"
            }
            assert_equal v2 [R $tgt HGET $key plain]
            assert_equal OK [R $tgt debug hfe-index-check]
        } err]
        if {$rc} {
            hfe_exp_cleanup $src
            error $err
        }
    }

    test "FIELDS loop: DEBUG HFE-INDEX-CHECK is OK on both nodes after the import" {
        foreach i {0 1} {
            assert_equal OK [R $i debug hfe-index-check]
        }
    }
}
