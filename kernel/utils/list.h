#ifndef TALIOS_UTILS_LIST_H
#define TALIOS_UTILS_LIST_H

#include "container.h"

/* Intrusive, circular doubly linked list with a sentinel head. */
struct List {
    struct List *prev;
    struct List *next;
};

static inline void ListInit(struct List *node){
    node->prev = node;
    node->next = node;
}

/* Insert node immediately before pos. Using the head as pos appends. */
static inline void ListForeAdd(struct List *node, struct List *pos){
    node->next = pos;
    node->prev = pos->prev;
    pos->prev->next = node;
    pos->prev = node;
}

/* Insert node immediately after pos. Using the head as pos prepends. */
static inline void ListBackAdd(struct List *pos, struct List *node){
    ListForeAdd(node, pos->next);
}

static inline int ListDelete(struct List *node){
    node->prev->next = node->next;
    node->next->prev = node->prev;
    ListInit(node);
    return 1;
}

static inline int ListIsEmpty(struct List *head){
    return head->next == head && head->prev == head;
}

static inline struct List *ListNext(struct List *node){
    return node->next;
}

static inline struct List *ListPrev(struct List *node){
    return node->prev;
}

static inline struct List *list_search(const struct List *head, const struct List *target){
    for(struct List *node = head->next; node != head; node = node->next){
        if(node == target) return node;
    }
    return 0;
}

#endif
