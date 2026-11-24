#include "arch.h"

#if defined(__aarch64__)
#include "arm64/paging.h"
#else
#include "riscv64/paging.h"
#endif

#define TABLE_ENTRIES (ARCH_PAGE_SIZE / sizeof(uint64))
#define ROOT_LEVEL (VM_LEVELS - 1)

static size_t
leaf_size(unsigned level)
{
  return (size_t)ARCH_PAGE_SIZE << (9 * level);
}

static unsigned
page_index(addr_t va, unsigned level)
{
  return (va >> (12 + 9 * level)) & (TABLE_ENTRIES - 1);
}

static uint64 *
table_va(const struct arch_vm *vm, addr_t pa)
{
  return vm->ops->table_va(vm->ops->ctx, pa);
}

static addr_t
alloc_table(const struct arch_vm *vm)
{
  addr_t pa = vm->ops->alloc_table(vm->ops->ctx);
  if (pa == ARCH_INVALID_PA)
    return pa;
  if (pa >= VM_PA_LIMIT || (pa & (ARCH_PAGE_SIZE - 1))) {
    vm->ops->free_table(vm->ops->ctx, pa);
    return ARCH_INVALID_PA;
  }
  uint64 *table = table_va(vm, pa);
  for (unsigned i = 0; i < TABLE_ENTRIES; i++)
    table[i] = 0;
  return pa;
}

int
arch_vm_init(struct arch_vm *vm, const struct arch_vm_ops *ops, int kernel)
{
  *vm = (struct arch_vm){ .ops = ops, .root = ARCH_INVALID_PA, .kernel = kernel != 0 };
  if (!ops || !ops->alloc_table || !ops->free_table || !ops->table_va)
    return ARCH_VM_INVALID;
  vm->root = alloc_table(vm);
  return vm->root == ARCH_INVALID_PA ? ARCH_VM_NOMEM : 0;
}

static int
valid_edit(const struct arch_vm *vm, addr_t va, size_t size)
{
  if (vm->root == ARCH_INVALID_PA || !vm_va_allowed(vm, va, 1))
    return 0;
  return (size == ARCH_PAGE_SIZE || size == ARCH_BLOCK_SIZE ||
          size == ARCH_GIGA_SIZE) && !(va & (size - 1));
}

static int
valid_flags(const struct arch_vm *vm, unsigned flags)
{
  if (flags & ~(ARCH_VM_WRITE | ARCH_VM_EXEC | ARCH_VM_USER | ARCH_VM_DEVICE))
    return 0;
  if (vm->kernel && (flags & ARCH_VM_USER))
    return 0;
  return (flags & (ARCH_VM_EXEC | ARCH_VM_DEVICE)) != (ARCH_VM_EXEC | ARCH_VM_DEVICE);
}

static int
map_leaf(struct arch_vm *vm, addr_t table_pa, unsigned level, addr_t va,
         addr_t pa, size_t size, unsigned flags)
{
  uint64 *slot = &table_va(vm, table_pa)[page_index(va, level)];
  if (size == leaf_size(level)) {
    if (*slot & PTE_VALID)
      return ARCH_VM_CONFLICT;
    *slot = pte_leaf(pa, level, flags);
    return 0;
  }

  if (*slot & PTE_VALID) {
    if (!pte_is_table(*slot, level))
      return ARCH_VM_CONFLICT;
    return map_leaf(vm, pte_pa(*slot), level - 1, va, pa, size, flags);
  }

  addr_t child = alloc_table(vm);
  if (child == ARCH_INVALID_PA)
    return ARCH_VM_NOMEM;
  int result = map_leaf(vm, child, level - 1, va, pa, size, flags);
  if (result != 0) {
    vm->ops->free_table(vm->ops->ctx, child);
    return result;
  }
  pte_link(slot, child);
  return 0;
}

static int
root_slot_fixed(const struct arch_vm *vm, addr_t va)
{
#if defined(__riscv)
  return vm->kernel && vm->shared_kernel && va >= RISCV64_KERNEL_BASE;
#else
  (void)vm;
  (void)va;
  return 0;
#endif
}

int
arch_vm_map(struct arch_vm *vm, addr_t va, addr_t pa, size_t size, unsigned flags)
{
  if (!valid_edit(vm, va, size) || !valid_flags(vm, flags) ||
      pa >= VM_PA_LIMIT || (pa & (size - 1)))
    return ARCH_VM_INVALID;
  if (root_slot_fixed(vm, va)) {
    uint64 pte = table_va(vm, vm->root)[page_index(va, ROOT_LEVEL)];
    if (!(pte & PTE_VALID))
      return ARCH_VM_CONFLICT;
  }
  int result = map_leaf(vm, vm->root, ROOT_LEVEL, va, pa, size, flags);
  if (result == 0)
    arch_tlb_sync();
  return result;
}

static uint64 *
find_leaf(const struct arch_vm *vm, addr_t va, unsigned *leaf_level)
{
  addr_t pa = vm->root;
  for (unsigned level = ROOT_LEVEL;; level--) {
    uint64 *slot = &table_va(vm, pa)[page_index(va, level)];
    if (!(*slot & PTE_VALID))
      return NULL;
    if (!pte_is_table(*slot, level)) {
      *leaf_level = level;
      return slot;
    }
    pa = pte_pa(*slot);
  }
}

int
arch_vm_lookup(const struct arch_vm *vm, addr_t va, struct arch_mapping *mapping)
{
  if (vm->root == ARCH_INVALID_PA || !vm_va_allowed(vm, va, 0))
    return ARCH_VM_INVALID;
  unsigned level;
  uint64 *slot = find_leaf(vm, va, &level);
  if (!slot)
    return ARCH_VM_ABSENT;
  size_t size = leaf_size(level);
  *mapping = (struct arch_mapping){
    .pa = pte_pa(*slot) + (va & (size - 1)),
    .size = size,
    .flags = pte_flags(*slot),
  };
  return 0;
}

static int
change_leaf(struct arch_vm *vm, addr_t va, size_t size, unsigned flags, int remove)
{
  if (!valid_edit(vm, va, size) || !valid_flags(vm, flags))
    return ARCH_VM_INVALID;
  unsigned level;
  uint64 *slot = find_leaf(vm, va, &level);
  if (!slot)
    return ARCH_VM_ABSENT;
  if (size != leaf_size(level) || (level == ROOT_LEVEL && root_slot_fixed(vm, va)))
    return ARCH_VM_CONFLICT;

  uint64 value = remove ? 0 : pte_leaf(pte_pa(*slot), level, flags);
  if (value != *slot)
    pte_replace(slot, value);
  return 0;
}

int
arch_vm_unmap(struct arch_vm *vm, addr_t va, size_t size)
{
  return change_leaf(vm, va, size, 0, 1);
}

int
arch_vm_protect(struct arch_vm *vm, addr_t va, size_t size, unsigned flags)
{
  return change_leaf(vm, va, size, flags, 0);
}

static void
free_tables(struct arch_vm *vm, addr_t pa, unsigned level, unsigned entries)
{
  if (level > 0) {
    uint64 *table = table_va(vm, pa);
    for (unsigned i = 0; i < entries; i++) {
      uint64 pte = table[i];
      if ((pte & PTE_VALID) && pte_is_table(pte, level))
        free_tables(vm, pte_pa(pte), level - 1, TABLE_ENTRIES);
    }
  }
  vm->ops->free_table(vm->ops->ctx, pa);
}

void
arch_vm_destroy(struct arch_vm *vm)
{
  if (vm->root == ARCH_INVALID_PA)
    return;
  unsigned entries = (!vm->kernel && vm->shared_kernel) ? TABLE_ENTRIES / 2 : TABLE_ENTRIES;
  free_tables(vm, vm->root, ROOT_LEVEL, entries);
  vm->root = ARCH_INVALID_PA;
  vm->shared_kernel = 0;
}

#if defined(__riscv)
int
riscv64_vm_reserve_kernel_slot(struct arch_vm *kernel, addr_t va)
{
  if (kernel->root == ARCH_INVALID_PA || !kernel->kernel || va < RISCV64_KERNEL_BASE)
    return ARCH_VM_INVALID;
  uint64 *slot = &table_va(kernel, kernel->root)[page_index(va, ROOT_LEVEL)];
  if (*slot & PTE_VALID)
    return pte_is_table(*slot, ROOT_LEVEL) ? 0 : ARCH_VM_CONFLICT;
  if (kernel->shared_kernel)
    return ARCH_VM_CONFLICT;
  addr_t child = alloc_table(kernel);
  if (child == ARCH_INVALID_PA)
    return ARCH_VM_NOMEM;
  pte_link(slot, child);
  arch_tlb_sync();
  return 0;
}

int
riscv64_vm_share_kernel(struct arch_vm *kernel, struct arch_vm *user)
{
  if (kernel->root == ARCH_INVALID_PA || user->root == ARCH_INVALID_PA ||
      !kernel->kernel || user->kernel || user->shared_kernel || kernel->ops != user->ops)
    return ARCH_VM_INVALID;
  uint64 *dst = table_va(user, user->root);
  const uint64 *src = table_va(kernel, kernel->root);
  for (unsigned i = TABLE_ENTRIES / 2; i < TABLE_ENTRIES; i++)
    dst[i] = src[i];
  kernel->shared_kernel = user->shared_kernel = 1;
  arch_tlb_sync();
  return 0;
}
#endif
