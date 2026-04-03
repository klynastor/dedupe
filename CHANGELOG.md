# Revision History

## v0.3 - 2026-04-02
 - Add support for 64-bit `time_t` on 32-bit systems.
 - Improve error cases where the filesystem itself does not support deduplication.

## v0.2 - 2026-03-14
 - To save on malloc overhead, allocate file/hash entries in contiguous blocks of 16MB, rather than
   one malloc() per entry.
 - Skip over "unwritten" extents when comparing extents between two files.
 - When comparing two groups of files with matching extents, search for existing hashes across any
   of the files in each group before resorting to rehashing.
 - Store the file list in a single sorted array rather than a red-black tree. This shrinks file
   entries from 72 to 40 bytes (on 64-bit systems).
 - Shrink the red-black tree header from 32 to 24 bytes (on 64-bit systems) by merging the `red`
   boolean value with the least-significant-bit of the `parent` pointer. This shrinks hash entries
   to fit in a single 64-byte cache line.
 - When deduplicating, if the number of files between two groups of matching extents exceeds the
   maximum number of open files for the process, then conserve FDs by opening and closing them
   as needed.
 - Reduce the number of deduplications by always deduping files in the direction of smaller groups
   to larger groups.
 - Many bug fixes.

## v0.1 - 2022-08-10
 - Initial version.
