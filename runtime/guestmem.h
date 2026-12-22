/* The guest address space (4 GB at G, with the Xbox's physical RAM mapped at 0, 0x80000000 and 0xF0000000) and crash reports:
 * the parts of the runtime that differ between POSIX and Windows. */
#ifndef STW_GUESTMEM_H
#define STW_GUESTMEM_H
#include <stdint.h>

int guestmem_map(void);                               /* reserves the guest space and sets G; 0 on success */
int guestmem_protect_ro(uint32_t addr, uint32_t size); /* debugging aid (STW_PROTECT): make guest memory read-only */
void guestmem_install_fault_handlers(void);           /* a crash prints the fault address and a host backtrace */
void host_backtrace(int max);                         /* host call stack to stderr */
#endif
