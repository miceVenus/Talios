#ifndef TALIOS_UTILS_BITMAP_H
#define TALIOS_UTILS_BITMAP_H

/* Bit zero is the least significant bit of word zero. Callers synchronize
 * concurrent access and supply valid bit indices for test, set and clear. */
#define BITMAP_WORD_BITS (sizeof(unsigned long) * __CHAR_BIT__)

static inline unsigned long bitmap_word_count(unsigned long bits){
    return bits / BITMAP_WORD_BITS + (bits % BITMAP_WORD_BITS != 0);
}

static inline int bitmap_test(const unsigned long *map, unsigned long bit){
    return (map[bit / BITMAP_WORD_BITS] >> (bit % BITMAP_WORD_BITS)) & 1UL;
}

static inline void bitmap_set(unsigned long *map, unsigned long bit){
    map[bit / BITMAP_WORD_BITS] |= 1UL << (bit % BITMAP_WORD_BITS);
}

static inline void bitmap_clear(unsigned long *map, unsigned long bit){
    map[bit / BITMAP_WORD_BITS] &= ~(1UL << (bit % BITMAP_WORD_BITS));
}

/* 
Return bits when the bitmap is full. Padding in its last word is ignored. 
find first free slot in range (0, bits) on given map
*/
static inline unsigned long bitmap_find_first_free(const unsigned long *map, unsigned long bits){
    unsigned long words = bitmap_word_count(bits);
    
    for(unsigned long word = 0; word < words; word++){
        unsigned long available = ~map[word];
        if(available){
            unsigned long bit = word * BITMAP_WORD_BITS + __builtin_ctzl(available);
            return bit < bits ? bit : bits;
        }
    }

    return bits;
}

#endif
