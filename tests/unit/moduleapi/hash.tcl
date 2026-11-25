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

    test "Unload the module - hash" {
        assert_equal {OK} [r module unload hash]
    }
}
