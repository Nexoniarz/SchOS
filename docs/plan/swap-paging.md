# Paging to swap

Active [swap areas](../architecture/power.md#swap-areas) back private anonymous
memory, including the heap and stack. Shared mappings, file-cache pages, and
device mappings stay resident. An x86-64 swap entry records the area, slot,
and permissions in a non-present PTE. A fault reads the page back. Fork can
read a swapped page straight into the child's copy and leave the parent's
entry in place.

The allocator signals `kswapd` when free memory falls below 1% of RAM, with
a floor of 256 pages. The worker scans address spaces round-robin, clears
accessed bits to give recently used pages a second chance, and aims for
twice the low watermark. `MADV_PAGEOUT` selects a range directly.
`/proc/vmstat` counts successful page reads and writes.

Eviction replaces the PTE under the fault lock, checks kernel copies and
futex waiters, and waits for TLB shootdowns before writing. Direct-map copies
publish temporary per-CPU pins. Syscalls that dereference validated user VAs
hold those ranges until return. While a slot is being read or written, its
I/O owner keeps it reserved so a concurrent unmap cannot release it too
soon. `munmap` and `MADV_DONTNEED` release discarded slots, and swapoff
brings the area's pages back before detaching it.

`make swap-check` uses a 512 MiB QEMU guest to exercise explicit pageout,
simultaneous faults, fork, protection changes, pipes, discards, automatic
reclaim, and swapoff. Its second guest powers off and verifies swapped
data after hibernation resume.
