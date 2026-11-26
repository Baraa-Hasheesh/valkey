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

start_cluster 2 0 {tags {external:skip cluster}} {
    test "FIELDS loop: a due field is not reclaimed during an import and is reclaimed after it" {
        set key "{t}hfe-import"
        set slot [R 0 CLUSTER KEYSLOT $key]
        set src [hfe_exp_slot_owner $slot]
        set tgt [expr {1 - $src}]
        set tgt_id [R $tgt CLUSTER MYID]
        set due [expr {[clock milliseconds] + 3000}]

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
        # hash has reached the target when its tracked expiry is set.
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
    }

    test "FIELDS loop: DEBUG HFE-INDEX-CHECK is OK on both nodes after the import" {
        foreach i {0 1} {
            assert_equal OK [R $i debug hfe-index-check]
        }
    }
}
