#include "buffer_cache.h"
#include "disk.h"
#include "semaphore.h"
#ifdef TALIOS_PAGER_CHECK
#include "printk.h"
static unsigned int device_reads;
static int write_error_state;
void buffer_check_arm_writeback_error(void){
    int idle = 0;
    __atomic_compare_exchange_n(&write_error_state, &idle, 1, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}
#endif

/* Only FAT sectors enter this cache. Each bucket has its own sleep lock
 * and replacement order. Successful writes are already on the device. */
enum { buckets_count = 32, ways = 4, sector_bytes = 512 };
struct sector_buffer {
    unsigned long sector;
    unsigned long used;
    unsigned char data[sector_bytes];
};
struct buffer_bucket {
    semaphore_t lock;
    unsigned long clock;
    struct sector_buffer buffers[ways];
};
static struct buffer_bucket buckets[buckets_count];

static int transfer_device_sector(long cmd, unsigned long sector, unsigned char *data){
#ifdef TALIOS_PAGER_CHECK
    /* The guest expects its first msync to fail, then checks the dirty
     * bytes again after eviction and a fresh read of the host image. */
    int armed = 1;
    if(cmd == ATA_READ_CMD) __atomic_fetch_add(&device_reads, 1, __ATOMIC_RELAXED);
    else if(__atomic_compare_exchange_n(&write_error_state, &armed, 2, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)){
        ColorPrintfk(GREEN, BLACK, "PAGER sector write failure injected\n");
        return 0;
    }
#endif
    return ide_transfer(cmd, sector, 1, data);
}

void buffer_cache_init(void){
    for(int i = 0; i < buckets_count; i++) semaphore_init(&buckets[i].lock, 1);
#ifdef TALIOS_PAGER_CHECK
    unsigned char scratch[sector_bytes];
    unsigned int pattern[] = {0, 1, 2, 3, 0, 4, 0, 1};
    unsigned int reads[]   = {1, 2, 3, 4, 4, 5, 5, 6};
    for(unsigned int i = 0; i < sizeof(pattern)/sizeof(pattern[0]); i++)
        if(!buffer_transfer(ATA_READ_CMD, pattern[i] * buckets_count, 1, scratch) ||
           device_reads != reads[i]){
            ColorPrintfk(RED, BLACK, "PAGER FAIL bucket LRU\n");
            return;
        }
    ColorPrintfk(GREEN, BLACK, "PAGER buffer LRU\n");
#endif
}

static int transfer_sector(long cmd, unsigned long sector, unsigned char *data){
    struct buffer_bucket *bucket = &buckets[sector % buckets_count];
    semaphore_acquire(&bucket->lock);
    struct sector_buffer *entry = bucket->buffers;
    int hit = 0;
    for(int i = 0; i < ways; i++){
        struct sector_buffer *b = &bucket->buffers[i];
        if(b->used && b->sector == sector){ entry = b; hit = 1; break; }
        if(b->used < entry->used) entry = b;
    }
    int ok = 1;
    if(cmd == ATA_WRITE_CMD){
        ok = transfer_device_sector(cmd, sector, data);
        if(ok) memcopy(data, entry->data, sector_bytes);
    }else{
        if(!hit) ok = transfer_device_sector(cmd, sector, entry->data);
        if(ok) memcopy(entry->data, data, sector_bytes);
    }
    entry->sector = sector;
    entry->used = ok ? ++bucket->clock : 0;
    semaphore_release(&bucket->lock);
    return ok;
}

int buffer_transfer(long cmd, unsigned long sector, long count, unsigned char *data){
    if(count <= 0 || (cmd != ATA_READ_CMD && cmd != ATA_WRITE_CMD)) return 0;
    for(long i = 0; i < count; i++)
        if(!transfer_sector(cmd, sector + i, data + i * sector_bytes)) return 0;
    return 1;
}
