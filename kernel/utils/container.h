#ifndef TALIOS_UTILS_CONTAINER_H
#define TALIOS_UTILS_CONTAINER_H

/* Recover the enclosing object from a pointer to one of its members. */
#define ContainerOf(ptr, type, member) \
    ((type *)((char *)(ptr) - __builtin_offsetof(type, member)))

#endif
