set testmodule [file normalize tests/modules/hash.so]

start_server {tags {"modules"}} {
    r module load $testmodule

    test {Module hash set} {
        r set k mystring
        assert_error "WRONGTYPE*" {r hash.set k "" hello world}
        r del k
        # "" = count updates and deletes of existing fields only
        assert_equal 0 [r hash.set k "" squirrel yes]
        # "a" = COUNT_ALL = count inserted, modified and deleted fields
        assert_equal 2 [r hash.set k "a" banana no sushi whynot]
        # "n" = NX = only add fields not already existing in the hash
        # "x" = XX = only replace the value for existing fields
        assert_equal 0 [r hash.set k "n" squirrel hoho what nothing]
        assert_equal 1 [r hash.set k "na" squirrel hoho something nice]
        assert_equal 0 [r hash.set k "xa" new stuff not inserted]
        assert_equal 1 [r hash.set k "x" squirrel ofcourse]
        assert_equal 1 [r hash.set k "" sushi :delete: none :delete:]
        r hgetall k
    } {squirrel ofcourse banana no what nothing something nice}

    test {Module hash delete of the last volatile field removes the hash from the HFE index} {
        r flushall
        r hsetex vh PX 60000 FIELDS 1 f v
        r hset vh plain 1
        assert_match {*keys_with_volatile_items=1*} [r info keyspace]
        # The module write goes through the index-aware updater (src/module.c).
        assert_equal 1 [r hash.set vh "" f :delete:]
        assert_equal 1 [r exists vh]
        assert_equal OK [r debug hfe-index-check]
        assert_match {*keys_with_volatile_items=0*} [r info keyspace]
    }

    test {Module hash write that keeps a volatile field keeps the hash in the HFE index} {
        r flushall
        r hsetex vh2 PX 60000 FIELDS 1 f v
        assert_match {*keys_with_volatile_items=1*} [r info keyspace]
        # Adds a plain field, so the hash still has a volatile field afterwards.
        assert_equal 0 [r hash.set vh2 "" plain x]
        assert_equal OK [r debug hfe-index-check]
        assert_match {*keys_with_volatile_items=1*} [r info keyspace]
    }

    test {Module hash delete of the far fields of a RAX hash keeps the HFE index exact} {
        r flushall
        r config set hash-max-listpack-entries 128
        # 100 near fields at +100 s and 50 far fields at +900 s, with
        # expiries that are not aligned to the RAX bucket end.
        for {set i 0} {$i < 100} {incr i} {
            r hsetex rx PX [expr {100000 + $i * 13 + 7}] FIELDS 1 n$i v
        }
        for {set i 0} {$i < 50} {incr i} {
            r hsetex rx PX [expr {900000 + $i * 17 + 3}] FIELDS 1 f$i v
        }
        assert_equal hashtable [r object encoding rx]
        # Enter the hash into the index through the reload path (dbAdd).
        r debug reload
        assert_equal OK [r debug hfe-index-check]
        assert_match {*keys_with_volatile_items=1*} [r info keyspace]
        # Delete the far fields through the module. The RAX shrinks to one bucket,
        # so the earliest expiry becomes the exact minimum of the near fields.
        for {set i 0} {$i < 50} {incr i} {
            assert_equal 1 [r hash.set rx "" f$i :delete:]
        }
        assert_equal 100 [r hlen rx]
        assert_equal OK [r debug hfe-index-check]
        assert_match {*keys_with_volatile_items=1*} [r info keyspace]
    }

    test "Unload the module - hash" {
        assert_equal {OK} [r module unload hash]
    }
}
