#ifndef TALIOS_BUFFER_CACHE_H
#define TALIOS_BUFFER_CACHE_H

void buffer_cache_init(void);
int buffer_transfer(long cmd, unsigned long sector, long count, unsigned char *data);
#ifdef TALIOS_PAGER_CHECK
void buffer_check_arm_writeback_error(void);
#endif
#endif
