#ifndef TALIOS_UTILS_HASH_TABLE_H
#define TALIOS_UTILS_HASH_TABLE_H

#include "list.h"

/* Fixed-bucket, intrusive hash table for unsigned long keys. The caller
 * owns the nodes and serializes access. Each key is unique in its table. */
enum { HASH_TABLE_BUCKETS = 32 };

struct HashNode {
    struct List link;
    unsigned long key;
};

struct HashTable {
    struct List buckets[HASH_TABLE_BUCKETS];
};

static inline void hash_table_init(struct HashTable *table){
    for(unsigned int i = 0; i < HASH_TABLE_BUCKETS; i++)
        ListInit(&table->buckets[i]);
}

static inline struct HashNode *hash_table_find(const struct HashTable *table, unsigned long key){
    const struct List *head = &table->buckets[key % HASH_TABLE_BUCKETS];
    for(struct List *link = head->next; link != head; link = link->next){
        struct HashNode *node = ContainerOf(link, struct HashNode, link);
        if(node->key == key) return node;
    }
    return 0;
}

/* Insert a detached node with a key known to be absent. */
static inline void hash_table_insert(struct HashTable *table, struct HashNode *node,
                                     unsigned long key){
    node->key = key;
    ListBackAdd(&table->buckets[key % HASH_TABLE_BUCKETS], &node->link);
}

/* Remove a linked node before freeing it or changing its key. */
static inline void hash_table_remove(struct HashNode *node){
    ListDelete(&node->link);
}

#endif
