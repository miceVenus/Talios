#include "min_heap.h"

void min_heap_init(struct MinHeap *heap, MinHeapLess less){
    *heap = (struct MinHeap){.less = less};
}

/* A node's 1-based array index spells its path in binary: discard the
 * leading 1, then follow 0 to the left or 1 to the right. This keeps
 * the tree complete without growing an array under the scheduler lock. */
static struct MinHeapNode *node_at(const struct MinHeap *heap, unsigned long index){
    struct MinHeapNode *node = heap->root;
    unsigned long bit = 1;
    while(bit <= index / 2) bit <<= 1;
    for(bit >>= 1; bit; bit >>= 1)
        node = index & bit ? node->right : node->left;
    return node;
}

static void replace_link(struct MinHeap *heap, struct MinHeapNode *old, struct MinHeapNode *next){
    struct MinHeapNode *parent = old->parent;
    if(!parent) heap->root = next;
    else if(parent->left == old) parent->left = next;
    else parent->right = next;
    if(next) next->parent = parent;
}

static void set_children(struct MinHeapNode *node, struct MinHeapNode *left, struct MinHeapNode *right){
    node->left = left;
    node->right = right;
    if(left) left->parent = node;
    if(right) right->parent = node;
}

/* Exchange the positions of two adjacent nodes, keeping every other node
 * in the same position in the complete tree. Payload addresses stay fixed. */
static void swap_with_parent(struct MinHeap *heap, struct MinHeapNode *child){
    struct MinHeapNode *parent = child->parent;
    int was_left = parent->left == child;
    struct MinHeapNode *sibling = was_left ? parent->right : parent->left;
    replace_link(heap, parent, child);
    set_children(parent, child->left, child->right);
    if(was_left) set_children(child, parent, sibling);
    else set_children(child, sibling, parent);
}

static void sift_up(struct MinHeap *heap, struct MinHeapNode *node){
    while(node->parent && heap->less(node, node->parent))
        swap_with_parent(heap, node);
}

static void sift_down(struct MinHeap *heap, struct MinHeapNode *node){
    while(node->left){
        struct MinHeapNode *least = node->left;
        if(node->right && heap->less(node->right, least)) least = node->right;
        if(!heap->less(least, node)) break;
        swap_with_parent(heap, least);
    }
}

void min_heap_push(struct MinHeap *heap, struct MinHeapNode *node){
    *node = (struct MinHeapNode){.owner = heap};
    unsigned long index = ++heap->size;
    if(index == 1){
        heap->root = node;
        return;
    }
    struct MinHeapNode *parent = node_at(heap, index / 2);
    node->parent = parent;
    if(index & 1) parent->right = node;
    else parent->left = node;
    sift_up(heap, node);
}

void min_heap_remove(struct MinHeap *heap, struct MinHeapNode *node){
    if(!min_heap_contains(heap, node)) return;
    struct MinHeapNode *last = node_at(heap, heap->size);
    replace_link(heap, last, 0);
    heap->size--;
    if(last != node){
        replace_link(heap, node, last);
        set_children(last, node->left, node->right);
        if(last->parent && heap->less(last, last->parent)) sift_up(heap, last);
        else sift_down(heap, last);
    }
    *node = (struct MinHeapNode){0};
}

struct MinHeapNode *min_heap_pop(struct MinHeap *heap){
    struct MinHeapNode *node = heap->root;
    if(node) min_heap_remove(heap, node);
    return node;
}
