#ifndef TALIOS_MIN_HEAP_H
#define TALIOS_MIN_HEAP_H

/* Intrusive binary min-heap. The caller owns the nodes and serializes
 * operations. Keys must be stable while linked; remove before rekeying.
 * Equal keys have no ordering unless the comparator supplies a tie-breaker. */
struct MinHeap;
struct MinHeapNode {
    struct MinHeapNode *parent, *left, *right;
    struct MinHeap *owner;
};

typedef int (*MinHeapLess)(const struct MinHeapNode *, const struct MinHeapNode *);

struct MinHeap {
    struct MinHeapNode *root;
    unsigned long size;
    MinHeapLess less;
};

void min_heap_init(struct MinHeap *heap, MinHeapLess less);
/* Push a detached node. Each node can belong to at most one heap. */
void min_heap_push(struct MinHeap *heap, struct MinHeapNode *node);
void min_heap_remove(struct MinHeap *heap, struct MinHeapNode *node);
struct MinHeapNode *min_heap_pop(struct MinHeap *heap);

static inline struct MinHeapNode *min_heap_peek(const struct MinHeap *heap){
    return heap->root;
}

/* Zero-initialize a new node before querying its membership for the first time. */
static inline int min_heap_contains(const struct MinHeap *heap, const struct MinHeapNode *node){
    return node->owner == heap;
}

#endif
