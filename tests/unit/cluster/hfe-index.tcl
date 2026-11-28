# HFE index: a slot delete removes the volatile hashes of that slot from the
# per-DB index, on the primary and on the replica. Scenario 19 of the HFE index
# task. DEBUG HFE-INDEX-CHECK replies OK only when the index matches the keyspace.

proc hfe_index_keys_with_volatile {r} {
    set line [$r info keyspace]
    set match [regexp -inline {keys_with_volatile_items=([\d]+)} $line]
    if {[llength $match] == 2} {
        return [lindex $match 1]
    } else {
        return 0
    }
}

start_cluster 1 1 {tags {external:skip cluster}} {
    foreach mode {SYNC ASYNC} {
        test "HFE index: CLUSTER FLUSHSLOT $mode removes the slot's volatile hashes from the index" {
            set slot [R 0 CLUSTER KEYSLOT "{t}a"]
            assert {$slot != [R 0 CLUSTER KEYSLOT "{u}c"]}

            R 0 flushall
            # Both replica and primary use the same encodings for the keys.
            R 0 config set hash-max-listpack-entries 128
            R 1 config set hash-max-listpack-entries 128
            R 0 hsetex "{t}a" PX 60000 FIELDS 1 f v
            R 0 config set hash-max-listpack-entries 2
            R 1 config set hash-max-listpack-entries 2
            R 0 hsetex "{t}b" PX 60000 FIELDS 3 f1 v1 f2 v2 f3 v3
            R 0 config set hash-max-listpack-entries 128
            R 1 config set hash-max-listpack-entries 128
            # A volatile hash in another slot, which the flush must not touch.
            R 0 hsetex "{u}c" PX 60000 FIELDS 1 f v

            assert_equal listpack [R 0 object encoding "{t}a"]
            assert_equal hashtable [R 0 object encoding "{t}b"]

            wait_for_ofs_sync [Rn 0] [Rn 1]
            assert_equal OK [R 0 debug hfe-index-check]
            assert_equal OK [R 1 debug hfe-index-check]
            assert_equal 3 [hfe_index_keys_with_volatile [Rn 0]]

            R 0 CLUSTER FLUSHSLOT $slot $mode
            assert_equal 0 [R 0 exists "{t}a"]
            assert_equal 0 [R 0 exists "{t}b"]
            assert_equal 1 [R 0 exists "{u}c"]
            assert_equal OK [R 0 debug hfe-index-check]
            assert_equal 1 [hfe_index_keys_with_volatile [Rn 0]]

            wait_for_ofs_sync [Rn 0] [Rn 1]
            # A cluster replica answers key reads with MOVED unless the client sends READONLY.
            R 1 readonly
            assert_equal 0 [R 1 exists "{t}a"]
            assert_equal 0 [R 1 exists "{t}b"]
            assert_equal 1 [R 1 exists "{u}c"]
            assert_equal OK [R 1 debug hfe-index-check]
            assert_equal 1 [hfe_index_keys_with_volatile [Rn 1]]
        }
    }
}
