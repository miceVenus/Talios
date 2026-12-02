/* Host-side regression for the allocator-free kernel heap. */
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include "../kernel/utils/container.h"
#include "../kernel/utils/min_heap.h"

enum { entries_count = 129 };
struct Entry {
    unsigned int key;
    struct MinHeapNode node;
    int live;
};

static struct Entry entries[entries_count];

static const struct Entry *entry_of(const struct MinHeapNode *node){
    return ContainerOf(node, const struct Entry, node);
}

static int less(const struct MinHeapNode *a, const struct MinHeapNode *b){
    return entry_of(a)->key < entry_of(b)->key;
}

static unsigned long check_tree(const struct MinHeap *heap, struct MinHeapNode *node,
                                struct MinHeapNode *parent, unsigned long index){
    if(!node){
        assert(index > heap->size);
        return 0;
    }
    assert(index <= heap->size && node->parent == parent && node->owner == heap);
    assert(!parent || !less(node, parent));
    return 1 + check_tree(heap, node->left, node, index * 2)
             + check_tree(heap, node->right, node, index * 2 + 1);
}

static void check_heap(const struct MinHeap *heap){
    unsigned long live = 0;
    for(unsigned int i = 0; i < entries_count; i++){
        assert(entries[i].live == min_heap_contains(heap, &entries[i].node));
        if(entries[i].live){
            assert(!less(&entries[i].node, min_heap_peek(heap)));
            live++;
        }
    }
    assert(live == heap->size);
    assert(check_tree(heap, heap->root, NULL, 1) == live);
}

static uint32_t random_word(void){
    static uint32_t state = 17;
    state = state * UINT32_C(1664525) + UINT32_C(1013904223);
    return state;
}

int main(void){
    struct MinHeap heap;
    min_heap_init(&heap, less);
    assert(!min_heap_pop(&heap));
    for(unsigned int i = 0; i < entries_count; i++){
        entries[i].key = entries_count - i;
        entries[i].live = 1;
        min_heap_push(&heap, &entries[i].node);
        check_heap(&heap);
    }
    for(unsigned int i = 0; i < 20000; i++){
        struct Entry *entry = &entries[random_word() % entries_count];
        if(heap.root && random_word() % 7 == 0){
            struct MinHeapNode *expected = heap.root;
            assert(min_heap_pop(&heap) == expected);
            entries[entry_of(expected) - entries].live = 0;
        }else if(entry->live){
            min_heap_remove(&heap, &entry->node);
            entry->live = 0;
        }else{
            entry->key = random_word() % 12; /* Exercise ties and both sift directions. */
            min_heap_push(&heap, &entry->node);
            entry->live = 1;
        }
        check_heap(&heap);
    }
    while(heap.root){
        struct MinHeapNode *removed = min_heap_pop(&heap);
        entries[entry_of(removed) - entries].live = 0;
        check_heap(&heap);
    }
}
