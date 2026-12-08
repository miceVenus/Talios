#include <assert.h>
#include "utils/hash_table.h"

int main(void){
    struct HashTable table;
    struct HashNode first, middle, last;
    hash_table_init(&table);
    assert(!hash_table_find(&table, 0));

    /* All three keys collide. Removing the middle must preserve both ends. */
    hash_table_insert(&table, &first, 0);
    hash_table_insert(&table, &middle, HASH_TABLE_BUCKETS);
    hash_table_insert(&table, &last, 2 * HASH_TABLE_BUCKETS);
    assert(hash_table_find(&table, HASH_TABLE_BUCKETS) == &middle);
    hash_table_remove(&middle);
    assert(!hash_table_find(&table, HASH_TABLE_BUCKETS));
    assert(hash_table_find(&table, 0) == &first);
    assert(hash_table_find(&table, 2 * HASH_TABLE_BUCKETS) == &last);

    /* Reuse the detached node in a different bucket. */
    hash_table_insert(&table, &middle, ~0UL);
    hash_table_remove(&first);
    hash_table_remove(&last);
    assert(!hash_table_find(&table, 0));
    assert(!hash_table_find(&table, 2 * HASH_TABLE_BUCKETS));
    assert(hash_table_find(&table, ~0UL) == &middle);
    hash_table_remove(&middle);
    assert(!hash_table_find(&table, ~0UL));
}
