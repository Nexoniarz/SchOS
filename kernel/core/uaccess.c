// User-memory access helpers — see include/core/uaccess.h for the rules.
//
// Everything here validates against the *current* process's page table
// (myproc()->pgdir), which is also the live CR3 while a syscall runs, so a
// range that passes access_ok() can be dereferenced directly by kernel
// code for the remainder of the syscall (single-threaded processes can't
// unmap it out from under us mid-call).

#include "core/types.h"
#include "core/defs.h"
#include "core/param.h"
#include "arch/memlayout.h"
#include "arch/mmu.h"
#include "core/proc.h"
#include "uapi/errno.h"
#include "core/uaccess.h"

int
access_ok(addr_t uaddr, uint64 size)
{
  addr_t a, end;

  if(size == 0)
    return 1;
  end = uaddr + size;
  if(end < uaddr || end > KERNBASE)
    return 0;
  user_hold(uaddr, size);
  for(a = PGROUNDDOWN(uaddr); a < end; a += PGSIZE)
    if(uva2ka(myproc()->pgdir, (char*)a) == 0)
      return 0;
  return 1;
}

// access_ok, for a range the kernel is about to store into directly: every
// page must also be one the program's mapping lets it write.
int
access_ok_write(addr_t uaddr, uint64 size)
{
  if(!access_ok(uaddr, size))
    return 0;
  for(addr_t a = PGROUNDDOWN(uaddr); size && a < uaddr + size; a += PGSIZE)
    if(!user_may_write(a))
      return 0;
  return 1;
}


void
user_prefault(addr_t uaddr, uint64 size)
{
  struct proc *p = myproc();
  if(!p || size == 0 || uaddr >= KERNBASE || uaddr + size < uaddr)
    return;
  addr_t end = uaddr + size > KERNBASE ? KERNBASE : uaddr + size;
  user_hold(uaddr, end - uaddr);
  for(addr_t a = PGROUNDDOWN(uaddr); a < end; a += PGSIZE)
    uva2ka(p->pgdir, (char *)a);
}

int
copy_from_user(void *dst, addr_t uaddr, uint64 n)
{
  if(uaddr + n < uaddr || uaddr + n > KERNBASE)
    return -EFAULT;
  if(copyin(myproc()->pgdir, uaddr, dst, n) < 0)
    return -EFAULT;
  return 0;
}

int
copy_to_user(addr_t uaddr, const void *src, uint64 n)
{
  if(uaddr + n < uaddr || uaddr + n > KERNBASE)
    return -EFAULT;
  if(copyout(myproc()->pgdir, uaddr, (void*)src, n) < 0)
    return -EFAULT;
  return 0;
}

long
strlen_user(addr_t uaddr)
{
  addr_t a = uaddr;

  while(a < KERNBASE && a - uaddr < USER_STR_MAX){
    user_hold(PGROUNDDOWN(a), PGSIZE);
    // Scan through the per-page kernel alias so an unmapped page is a
    // clean failure instead of a fault.
    // Pinned for the scan: the swapper must not take the page mid-way.
    char *ka = uva_pin(myproc()->pgdir, a, 0);
    if(ka == 0)
      return -EFAULT;
    addr_t pgend = PGROUNDDOWN(a) + PGSIZE;
    for(; a < pgend; a++, ka++)
      if(*ka == 0){
        uva_unpin();
        return a - uaddr;
      }
    uva_unpin();
  }
  return -EFAULT;
}
