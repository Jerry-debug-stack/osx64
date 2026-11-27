# Bounded block cache for native builds (proposal)

Status: implemented in osx64. Writeback is the default for eligible AHCI
filesystems. `block.cache=read` and `block.cache=off` are boot-time overrides.

## Sequence

1. Add a bounded physical-block **read** cache with invalidation after
   direct writes. Validate partition/raw views and eviction.
   Once it covers the existing read workload, disable and remove the separate
   whole-file cache rather than maintain two copies of the same data.
2. Add writeback as an opt-in QEMU mode, with the same block index, dirty
   budget, retirement worker, and sync barriers below. Do not enable it on
   the 8570p during initial validation.

## Why place it below ext2

The current whole-file cache is read-only, defaults to 64 MiB, and has no
eviction. Every ext2 data, inode-table, bitmap, directory, and superblock
write reaches `partition_write()` and the device before returning. Caching
only small regular files would leave the metadata write traffic intact and
would require the cache to own inodes across close, unlink, and rename. A
physical-block cache can cover the metadata and data together, and raw device
reads can observe the same dirty bytes.

## First implementation boundary

- Key entries by physical disk and aligned 4 KiB disk offset. Support 512-byte
  and 4096-byte logical sectors. Partial writes fill the missing bytes from
  the device before becoming dirty. Keep a hash index and clean/dirty LRU
  lists; never scan the full cache to find a sector.
- Start with a 256 MiB total data budget and a 64 MiB dirty budget in QEMU.
  Both are hard ceilings, including sectors read for partial writes. The old
  whole-file cache is bypassed on AHCI disks covered by this cache. Report
  the new cache budget and occupancy in sysfs. Admit
  small ext2 block operations; large sequential raw I/O bypasses admission.
- Enable writeback only for ext2 writes to an AHCI disk with a working flush
  path. USB, direct `/dev/sd*` writes, and unsupported devices stay
  write-through. All reads, including raw device reads, must consult dirty
  cached sectors. Reject raw writes overlapping a mounted filesystem: ext2's
  in-memory bitmaps and counters cannot be repaired by invalidating blocks.
  For unmounted ranges, direct raw writes first retire overlapping dirty
  sectors, then invalidate the overlap after the direct write. Mark ext2's
  block and superblock write call sites explicitly; do not infer a caller
  from a partition number.
- Clean entries retire by LRU. Dirty entries retire after 5 seconds, at dirty
  budget pressure, at total-budget pressure, or on `sync`/`fsync`/`umount`/
  shutdown. One kernel worker wakes once per second and checks the oldest
  first-dirty timestamp. There is no timer or thread per entry; repeated
  writes to the same dirty entry do not reset its age. A failed
  write retains dirty data and a sticky error; it is never discarded or
  reported as durable. If pressure cannot retire it, new writes return I/O
  error rather than exceed the budget.
- `sync` calls ext2 `sync_fs` to materialize the in-memory superblock and
  group-descriptor counters, then drains dirty blocks through a completion
  generation and invokes the device flush. It continues
  to other disks after one fails. `fsync` currently calls system-wide sync,
  which is stronger but sufficient here. `umount` must complete this sequence
  before detaching a filesystem. Manual USB unplug remains write-through.

## Concurrent `sync` boundary

`sync` does not freeze the whole VFS for the duration of physical I/O.
`sync_fs` briefly holds the mount/namespace locks while it submits ext2's
in-memory counters. The cache then captures a generation for each disk and
flushes entries dirty before that boundary. Later writers can enter and are
assigned later generations; readers continue to see their latest cached
bytes. A write that has not completed when `sync` starts is not promised by
that call. A block changed after its DMA submission remains dirty after the
device flush; its earlier submitted contents have been persisted.
The current newlib `fsync(fd)` validates the descriptor and calls global
`os_sync()`; it does not maintain per-file dirty block ownership.
`O_SYNC` on a regular ext2 or raw block descriptor now also calls the global
sync after each successful write, once VFS write locks have been released.
This is stronger and more expensive than a per-file durability barrier.
Read-only `/sys/block_cache/` counters expose the selected mode, resident/dirty bytes,
lookup counts, and writeback completions/errors for QEMU measurements.
Raw block-file writes take the physical disk's write gate across the mounted
range check and the I/O; mount publication takes that gate too. This prevents
a mount from appearing between the check and the raw write. A writeback error
retains dirty blocks and stops new cached writes; the periodic worker skips
the failing disk until an explicit `sync` retries it.

Writeback selects up to 128 dirty entries in age order, sorts that bounded
batch by disk offset and combines adjacent 4 KiB blocks into AHCI commands
of at most 32 KiB. Memory pressure falls back to single-block writes.
`/sys/block_cache/writeback_commands` counts successful merged writes
alongside `writeback_blocks`. The dirty-budget pressure path flushes all
eligible dirty entries for the selected disk before admitting another block.

## Existing filesystem metadata

`ext2_inode_cache` has 64 **hash buckets**, not a 64-inode cap. It owns no
references; live dentries and files keep their inodes alive. The VFS retains
up to 1024 unused dentries, which indirectly retain some inodes. The cached
inode table blocks in the proposed block cache can serve a later inode reload
even after the in-memory inode object is released. Enlarging dentry retention
or the inode hash is a separate, measured optimization.

Ext2 already keeps the superblock, group descriptors, and block/inode bitmaps
in memory. Inode table and bitmap changes call `ext2_rw_block()` today; that
call will update the block cache immediately, while physical writeback is
deferred. The superblock and group counters are submitted by `sync_fs`, so the
block cache cannot replace that filesystem callback. Dentries are namespace
objects; their durable names live in ext2 directory blocks that also flow
through the block cache.

## Lock and lifetime rules

The cache belongs to the physical disk, not an inode or partition. Entries
pin the disk while resident. One short-held global spinlock protects the hash,
age lists and counters; a per-entry mutex protects data fill, reads, writes,
and DMA submission. The spinlock is released before driver I/O. A disk flush
mutex serializes each disk's writeback and hardware flush sequence.
The existing disk I/O admission count covers callbacks. Flush takes a dirty
generation snapshot, retires entries through that generation, and serializes
with concurrent writes to each entry. Offline waits for admitted I/O and
refuses to discard dirty entries after a failed flush. The background worker
does not take VFS namespace locks.

## Durability boundary

Writeback acknowledges a write before the disk has it. A crash can lose up to
the retirement interval, and ext2 has no journal to make a multi-block update
atomic. Successful `sync`/`fsync`/`umount` means cached writes and the device
flush completed; a failure is returned. The first QEMU round should inject a
write failure and verify dirty entries remain, `sync` reports failure, and a
retry can retire them. A power-cut test is separate and cannot promise ext2
transactional recovery.

This changes ext2's current error model: several allocation and inode-update
paths undo their in-memory change when `ext2_rw_block()` fails immediately.
A cache admission success cannot promise a later physical write will succeed.
The first writeback version therefore keeps dirty blocks on failure, exposes
a sticky disk writeback error, rejects additional cached writes on that disk,
and reports the failure to `sync`/`fsync`/`umount`. It does not claim to undo
ext2 operations already acknowledged to callers. Whether that risk is
acceptable on real hardware is a separate decision after QEMU validation.

## Validation

The QEMU overlay test verified default mode, write/read, `O_SYNC`, `sync`,
unmount, raw/partition write admission and reboot persistence. In that run,
739 dirty 4 KiB blocks used 116 AHCI write commands. Forced device failure,
dirty-budget pressure and power-cut behavior still lack running validation.
