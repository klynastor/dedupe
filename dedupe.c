/* dedupe.c - Deduplicate files based on extents/reflinks */
/* Written by Byron Stanoszek <gandalf@winds.org>  - Aug 10 2022 */

// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2022-2026 Byron Stanoszek

#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#define _TIME_BITS 64

#include <stdlib.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <getopt.h>
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <unistd.h>
#include <xxhash.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/resource.h>
#include <linux/fs.h>
#include <linux/kdev_t.h>
#include <linux/fiemap.h>
#include <linux/close_range.h>

#define VERSION "0.3 - Apr  2 2026"

#define HASH_MAGIC    0x6b73dc79
#define HASH_VERSION  0

#define DEFAULT_DB    "/etc/dedupe.db"  // Default hash database
#define DEFAULT_MIN   4096              // Default minimum file size for inspection

#define HEAP_ALLOC_STEP  (1048576*16)   // Alloc file/hash entries in blocks of 16MB

#define u32 unsigned int
#define u64 unsigned long long

/* Generic min() and max() functions */
#undef min
#undef max
#define min(x,y) ({ typeof(x) _x=x; typeof(y) _y=y; (_x < _y)?_x:_y; })
#define max(x,y) ({ typeof(x) _x=x; typeof(y) _y=y; (_x > _y)?_x:_y; })

/* Path prediction */
#define likely(x)   __builtin_expect((x), 1)
#define unlikely(x) __builtin_expect((x), 0)

/* File list */
static struct file_entry {
  char *path;    // File path
  off_t len;     // File size in bytes
  time_t mtime;  // Modification time
  dev_t dev;     // Filesystem device
  ino_t inode;   // Inode number
} *files;

static size_t files_mem;  // Total memory allocated by the 'files' array
static int files_cnt;     // Number of entries used in the 'files' array

/* Red-black tree node pointers */
typedef struct rbnode {
  uintptr_t parent_color;  // Parent node + color (LSB)
  struct rbnode *left;     // Left child node
  struct rbnode *right;    // Right child node
} NODE;

/* Root node */
static NODE *root;

struct hash_entry {
  NODE node;          // Red-black tree pointers

  dev_t dev;          // Filesystem device
  ino_t inode;        // Inode number
  time_t mtime;       // Modification time
  off_t len;          // File size in bytes
  XXH64_hash_t hash;  // Hash value
};

struct dedupe {
  int fd;                 // File descriptor (-1 = File not open)
  int group;              // dd[] index representing the group master of each group
  int group_size;         // Number of members in group (set on group master)
  bool ignored;           // 1=File excluded from future operations
  bool cached;            // 1=File was hashed or deduplicated; file cache needs freed
  struct fiemap *fiemap;  // Pointer to file extent map
  XXH64_hash_t hash;      // 64-bit hash of file contents
};

static dev_t *bad_devices;   // List of filesystem devices that do not support deduplication
static int num_bad_devices;

static char  *command;
static XXH64_state_t *hash_state;
static int   max_open_files;
static u32   dedupe_files;
static off_t dedupe_bytes;
static int   activity_flag;  // Activity bitmask; see AF_* definitions below

/* Default options */
static char *hash_db_file=DEFAULT_DB;
static bool clear;
static bool force;
static bool dry_run;
static bool quiet;
static bool recurse;
static int  verbose;
static bool one_fs;
static off_t min_len=DEFAULT_MIN;

/* Activity bitmask flags */
#define AF_SUCCESS  0x01  // Successful file scan
#define AF_ERROR    0x02  // Error scanning file

/* Static Functions */
static void scan_file(int dfd, char *path, char *name, dev_t parent);
static void scan_dir(int dfd, char *path, char *name, dev_t parent);
static int cmp_file(const void *a, const void *b);
static bool cmp_extents(struct fiemap *a, struct fiemap *b);
static void process_files(void);
static void dedupe_list(struct file_entry *list, int num);
static off_t deduplicate(int from_fd, int to_fd, off_t offset, size_t len);

/* Hash database routines */
static struct hash_entry *lookup_hash(struct file_entry *file);
static bool hash_cmp(NODE *ins, NODE *n);
static void read_hash_db(char *filename);
static void write_hash_db(char *filename);
static void write_hash_entry(NODE *n);
static bool flush_writes(void);
static bool hash_file(int fd, off_t size, XXH64_hash_t *hash);
static struct hash_entry *alloc_hash_entry(void);
static void free_hash_entry(void *ptr);

/* Red-Black tree functions */
static void rbtree_link_node(NODE *ins, bool (*node_cmp)(NODE *ins, NODE *n));
static void rbtree_unlink_node(NODE *n);
static void rbtree_walk(NODE *n, void (*node_callback)(NODE *n));


/**** Main Program *******************************************************************************/

// Main program entry.
//
int main(int argc, char *argv[])
{
  struct rlimit rlim;
  char *default_dir[]={".", NULL};
  int i;

  command=*argv;

  while((i=getopt(argc, argv, "cd:fhnqrs:vVx?")) != -1) {
    switch(i) {
    case 'c':  /* Clear hash database */
      clear=1;
      break;
    case 'd':  /* Database file */
      hash_db_file=optarg;
      break;
    case 'f':  /* Force hashing */
      force=1;
      break;
    case 'n':  /* Dry run */
      dry_run=1;
      break;
    case 'q':  /* Quiet */
      quiet=1;
      break;
    case 'r':  /* Recurse into directories */
      recurse=1;
      break;
    case 's':  /* Size */
      min_len=strtoll(optarg, NULL, 0);
      if(min_len < 1) {
        fprintf(stderr, "%s: Minimum length must be at least 1\n", command);
        return 1;
      }
      break;
    case 'v':  /* Verbose */
      verbose++;
      break;
    case 'V':  /* Version info */
      printf("dedupe version %s\n", VERSION);
      return 0;
    case 'x':  /* One filesystem */
      one_fs=1;
      break;
    case '?':
    case 'h':
      fprintf(stderr,
              "Usage: %s [options] [files|directories] ...\n"
              "Options:\n"
              "  -c         Clear hash database before beginning\n"
              "  -d dbfile  Database for saving hashes between runs; default=%s\n"
              "  -f         Force hashing (do not use hash db)\n"
              "  -n         Do not deduplicate (still updates hash db)\n"
              "  -q         Be quiet (don't display statistics)\n"
              "  -r         Recurse into directories\n"
              "  -s size    Only dedupe files of 'size' or greater; default=%llu\n"
              "  -x         Only scan one filesystem\n"
              "  -v         Be verbose; maximum level is -vvv\n"
              "  -V         Display version information and exit\n\n",
              command, DEFAULT_DB, (u64)DEFAULT_MIN);
      fprintf(stderr, "dedupe version %s\n", VERSION);
      return 1;
    }
  }

  argv += optind;
  argc -= optind;
  if(argc < 1)
    argv=default_dir;

  if(!(hash_state=XXH64_createState())) {
    fprintf(stderr, "%s: Error creating XXH64 state\n", command);
    return 1;
  }

  /* Close all files besides stdin/stdout/stderr */
  close_range(3, ~0U, CLOSE_RANGE_UNSHARE);

  /* Increase the maximum number of open files */
  getrlimit(RLIMIT_NOFILE, &rlim);
  rlim.rlim_cur=rlim.rlim_max;
  setrlimit(RLIMIT_NOFILE, &rlim);

  /* Reread the new maximum */
  getrlimit(RLIMIT_NOFILE, &rlim);
  max_open_files=rlim.rlim_cur-3;

  // Pass 1: Scan all files and record length, fs device, and inode number sorted by file length.
  for(i=0;argv[i];i++)
    scan_file(AT_FDCWD, "", argv[i], 0);
  qsort(files, files_cnt, sizeof(struct file_entry), cmp_file);

  // Pass 2: Load hashes from previous run.
  if(!force && !clear)
    read_hash_db(hash_db_file);

  // Pass 3: Iterate through the file list looking for files that match by size and device. Hash
  // files and attempt to deduplicate them.
  process_files();

  // Pass 4: Write hash database for next run.
  if(!force)
    write_hash_db(hash_db_file);

  /* Tally results */
  if(!quiet && (activity_flag & AF_SUCCESS)) {
    if(dry_run)
      printf("%u file%s ready for deduplication\n", dedupe_files, (dedupe_files == 1)?"":"s");
    else
      printf("%u file%s deduplicated; %llu byte%s saved.\n",
             dedupe_files, (dedupe_files == 1)?"":"s",
             (u64)dedupe_bytes, (dedupe_bytes == 1)?"":"s");
  }

  return (activity_flag == (AF_SUCCESS|AF_ERROR))?2:(activity_flag == AF_ERROR)?1:0;
}

// Check if 'dev' is on the list of devices that do not support deduplication.
// Returns 1 if true, 0 otherwise.
//
static bool is_bad_dev(dev_t dev)
{
  int i;

  for(i=0;i < num_bad_devices;i++)
    if(bad_devices[i] == dev)
      return 1;

  return 0;
}

static void scan_file(int dfd, char *path, char *name, dev_t parent)
{
  struct stat stat;
  char fullpath[PATH_MAX];
  int len;

  len=snprintf(fullpath, sizeof(fullpath), "%s%s%s", path, (*path && strcmp(path, "/"))?"/":"",
               name);
  if(len >= sizeof(fullpath)) {
    fprintf(stderr, "%s%s%s: Path name too long\n", path, (*path && strcmp(path, "/"))?"/":"",
            name);
    activity_flag |= AF_ERROR;
    return;
  }
  if(!parent) {
    /* Strip trailing slashes from pathname */
    while(len > 1 && fullpath[len-1] == '/')
      len--;
    fullpath[len]='\0';
  }

  /* Get file size, device, and inode */
  if(fstatat(dfd, name, &stat, AT_SYMLINK_NOFOLLOW)) {
    perror(fullpath);
    activity_flag |= AF_ERROR;
    return;
  }

  if(!MAJOR(stat.st_dev)) {
    if(!parent) {
      fprintf(stderr, "%s: Is a pseudo-filesystem\n", fullpath);
      activity_flag |= AF_ERROR;
    }
  } else if(S_ISDIR(stat.st_mode)) {
    if(!parent || (recurse && (!one_fs || parent == stat.st_dev))) {
      /* Do not recurse into a read-only filesystem */
      if(parent != stat.st_dev && faccessat(dfd, name, W_OK, 0) && errno == EROFS) {
        if(!parent) {
          perror(fullpath);
          activity_flag |= AF_ERROR;
        }
      } else
        scan_dir(dfd, fullpath, name, stat.st_dev);
    }
  } else if(S_ISREG(stat.st_mode)) {
    activity_flag |= AF_SUCCESS;
    if(stat.st_size >= min_len) {
      /* Append file entry to 'files' list */
      if(files_cnt >= files_mem/sizeof(struct file_entry)) {
        files_mem += HEAP_ALLOC_STEP;
        if(!(files=realloc(files, files_mem))) {
          perror(command);
          exit(1);
        }
      }
      files[files_cnt].path=strdup(fullpath);
      files[files_cnt].len=stat.st_size;
      files[files_cnt].mtime=stat.st_mtime;
      files[files_cnt].dev=stat.st_dev;
      files[files_cnt].inode=stat.st_ino;
      if(!files[files_cnt].path) {
        perror(command);
        exit(1);
      }

      files_cnt++;
    }
  }
}

static void scan_dir(int dfd, char *path, char *name, dev_t parent)
{
  DIR *d;
  struct dirent *ent;
  int fd;

  if((fd=openat(dfd, name, O_RDONLY|O_DIRECTORY)) == -1) {
    perror(path);
    activity_flag |= AF_ERROR;
    return;
  }
  if(!(d=fdopendir(fd))) {
    perror(path);
    close(fd);
    activity_flag |= AF_ERROR;
    return;
  }

  activity_flag |= AF_SUCCESS;

  while((ent=readdir(d))) {
    /* Skip . and .. */
    if(!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, ".."))
      continue;

    /* Skip entry if it is known to not be a regular file or directory */
    if(ent->d_type != DT_REG && ent->d_type != DT_DIR && ent->d_type != DT_UNKNOWN)
      continue;

    scan_file(dirfd(d), path, ent->d_name, parent);
  }

  closedir(d);
}

// Callback function during qsort() comparison between two file entries.
//
static int cmp_file(const void *a, const void *b)
{
  const struct file_entry *A=a, *B=b;

  if(A->len != B->len)
    return (A->len < B->len)?-1:1;
  if(A->dev != B->dev)
    return (A->dev < B->dev)?-1:1;
  return 0;
}

// Compare two extent maps from two different files, ignoring file holes and "unwritten extent"
// entries. Returns 1 if the physical/logical extents match, 0 otherwise.
//
static bool cmp_extents(struct fiemap *a, struct fiemap *b)
{
  int i=0, j=0;

  while(1) {
    while(i < a->fm_mapped_extents && (a->fm_extents[i].fe_flags & FIEMAP_EXTENT_UNWRITTEN))
      i++;
    while(j < b->fm_mapped_extents && (b->fm_extents[j].fe_flags & FIEMAP_EXTENT_UNWRITTEN))
      j++;

    if(i >= a->fm_mapped_extents || j >= b->fm_mapped_extents)
      return (i >= a->fm_mapped_extents && j >= b->fm_mapped_extents);

    if(a->fm_extents[i].fe_logical != b->fm_extents[j].fe_logical ||
       a->fm_extents[i].fe_physical != b->fm_extents[j].fe_physical ||
       a->fm_extents[i].fe_length != b->fm_extents[j].fe_length)
      return 0;

    i++, j++;
  }
}

// Iterate through the file list looking for files that match by size and device. Hash files and
// attempt to deduplicate them.
//
static void process_files()
{
  off_t prev_len;
  dev_t prev_dev;
  int i=0, start;

  if(!files_cnt)
    return;

  /* Collect files until finding a non-matching filesize or device */
  do {
    start=i;
    prev_len=files[i].len;
    prev_dev=files[i].dev;
    for(++i;i < files_cnt && files[i].len == prev_len && files[i].dev == prev_dev;i++);
    if(i-start > 1 && !is_bad_dev(files[start].dev))
      dedupe_list(files+start, i-start);
  } while(i < files_cnt);
}

// Deduplicate the list of files specified in 'list'. All files must have a matching filesize and
// device number.
//
// FDs for each file in 'list' are kept open during the whole operation. If the number of files
// exceeds 'max_open_files', then conserve FDs and only open files as needed.
//
// Order of operations:
// - First, scan files in 'list' for duplicate inodes. These are hard links; all duplicates are
//   ignored.
// - Second, read the extent map for each remaining file in 'list'. Files with identical extent
//   maps are grouped together, with the first index of each group becoming the group master.
//   Unique files are placed in their own group.
// - Next, scan the hash table to find at least one valid hash for any file in each group. If none
//   are found, then hash the file belonging to the group master, and store this hash in the table.
// - Last, compare hashes between groups. If equal, then deduplicate all files from the smaller
//   groups into the group master's file of the largest group.
//
static void dedupe_list(struct file_entry *list, int num)
{
  struct dedupe *dd;
  struct fiemap *fiemap;
  struct stat stat;
  struct hash_entry *hash;
  off_t cursor, len, bytes;
  int i, j, src, dest, largest_size, largest_group, num_ignored=0, num_groups=0, num_entries;
  int count;
  bool conserve_fds=0, found;

  if(!(dd=calloc(num, sizeof(struct dedupe)))) {
    perror(command);
    exit(1);
  }

  /* Eliminate duplicates via inode number */
  for(i=0;i < num;i++) {
    dd[i].fd=-1;
    if(!dd[i].ignored)
      for(j=i+1;j < num;j++)
        if(!dd[j].ignored && list[i].inode == list[j].inode) {
          dd[j].ignored=1;
          num_ignored++;
        }
  }

  if(num_ignored >= num-1)
    goto end;  // All duplicates accounted for

  /* If the number of files exceeds 'max_open_files', flag that we have to conserve FDs */
  if(num-num_ignored > max_open_files)
    conserve_fds=1;

  /* Read extent map for all remaining files */
  for(i=0;i < num;i++) {
    if(dd[i].ignored)
      continue;

    /* Open file */
    if((dd[i].fd=open(list[i].path, O_RDONLY|O_NOCTTY)) == -1) {
      perror(list[i].path);
      dd[i].ignored=1;
      continue;
    }
    if(fstat(dd[i].fd, &stat)) {
      perror(list[i].path);
      dd[i].ignored=1;
      close(dd[i].fd);
      continue;
    }
    if(!S_ISREG(stat.st_mode) || stat.st_size != list[i].len) {
      if(verbose)
        fprintf(stderr, "%s: File changed as we read it\n", list[i].path);
      dd[i].ignored=1;
      close(dd[i].fd);
      continue;
    }

    /* Read extent map */
    j=1024;
    while(1) {
      free(dd[i].fiemap);
      if(!(fiemap=dd[i].fiemap=malloc(sizeof(struct fiemap)+j*sizeof(struct fiemap_extent)))) {
        perror(command);
        exit(1);
      }
      fiemap->fm_start=0;
      fiemap->fm_length=list[i].len;
      fiemap->fm_flags=0;
      fiemap->fm_mapped_extents=0;
      fiemap->fm_extent_count=j;
      fiemap->fm_reserved=0;
      if(ioctl(dd[i].fd, FS_IOC_FIEMAP, dd[i].fiemap)) {
        if(errno == EOPNOTSUPP) {
          if(one_fs) {
            fprintf(stderr, "%s: Filesystem does not support deduplication. Quitting program.\n",
                    list[i].path);
            exit(1);
          }
          fprintf(stderr, "%s: Filesystem does not support deduplication\n", list[i].path);

          /* Add device to list of unsupported devices */
          if(!(num_bad_devices % 32)) {
            if(!(bad_devices=realloc(bad_devices, (num_bad_devices+32)*sizeof(dev_t)))) {
              perror(command);
              exit(1);
            }
          }
          bad_devices[num_bad_devices++]=list[i].dev;
          goto end;  /* We're done with this list */
        } else {
          fprintf(stderr, "%s: Unable to read extent map: %s\n", list[i].path, strerror(errno));
          dd[i].ignored=1;
          close(dd[i].fd);
          goto next;
        }
      }
      if(fiemap->fm_mapped_extents == j &&
         !(fiemap->fm_extents[j-1].fe_flags & FIEMAP_EXTENT_LAST)) {
        j *= 2;
        continue;  // Did not read in the entire extent map; try again with a larger buffer
      }
      break;
    }

    if(conserve_fds) {
      close(dd[i].fd);
      dd[i].fd=-1;
    }

    dd[i].group=-1;

    /* Compare extent map against the files we have so far */
    for(j=0;j < i;j++) {
      if(!dd[j].ignored && (dd[j].group == j || dd[j].group == -1) &&
         cmp_extents(dd[i].fiemap, dd[j].fiemap)) {
        if(dd[j].group == -1) {
          /* Create new group */
          dd[j].group=j;
          dd[j].group_size=1;
          ++num_groups;
        }
        dd[i].group=j;
        dd[j].group_size++;
        break;
      }
    }

    next:;
  }

  /* Make all ungrouped files become the master of their own group */
  for(i=0;i < num;i++)
    if(!dd[i].ignored && dd[i].group == -1) {
      dd[i].group=i;
      dd[i].group_size=1;
      ++num_groups;
    }

  /* Stop if we only have 1 or less group or less (nothing to deduplicate) */
  if(num_groups <= 1)
    goto end;

  /* One file from each group now needs to be hashed to determine if the groups are equal */
  for(i=0;i < num;i++) {
    if(dd[i].ignored)
      continue;
    if(dd[i].group != i)
      continue;  // Only consider group masters

    // Loop through all the files in group 'i' and retrieve any pre-existing hash for this
    // (dev,inode) tuple from the hash database. If the modification time is still the same, then
    // it is assumed the file has not changed and a rehash is not necessary.
    for(j=i,found=0;j < num;j++) {
      if(dd[j].group == i && (hash=lookup_hash(&list[j]))) {
        if(hash->mtime == list[j].mtime && hash->len == list[j].len) {
          dd[i].hash=hash->hash;
          found=1;
          break;
        } else {
          rbtree_unlink_node((NODE *)hash);
          free_hash_entry(hash);
        }
      }
    }

    if(!found) {
      /* No hash exists for this file group, so hash the file contents now */
      dd[i].cached=1;
      if(verbose > 2)
        fprintf(stderr, "Hashing %s\n", list[i].path);

      /* Reopen FD if we're conserving FDs */
      if(conserve_fds) {
        if((dd[i].fd=open(list[i].path, O_RDONLY|O_NOCTTY)) == -1) {
          perror(list[i].path);
          dd[i].ignored=1;
          continue;
        }
      }

      if(!hash_file(dd[i].fd, list[i].len, &dd[i].hash)) {
        perror(list[i].path);
        dd[i].ignored=1;
        close(dd[i].fd);
        continue;
      }

      if(conserve_fds) {
        close(dd[i].fd);
        dd[i].fd=-1;
      }

      /* Insert new hash entry in the database */
      hash=alloc_hash_entry();
      hash->dev=list[i].dev;
      hash->inode=list[i].inode;
      hash->mtime=list[i].mtime;
      hash->len=list[i].len;
      hash->hash=dd[i].hash;
      rbtree_link_node((NODE *)hash, hash_cmp);
    }
  }

  /* Compare the hash of all of the group masters and deduplicate files if they are equal */
  while(num_groups > 1) {
    for(i=0;i < num;i++) {
      if(dd[i].ignored)
        continue;
      if(dd[i].group != i)
        continue;  // Only consider group masters

      /* Look for the largest group with a matching hash */
      for(j=0,largest_size=0,largest_group=-1;j < num;j++)
        if(i != j && !dd[j].ignored && dd[j].group == j && dd[i].hash == dd[j].hash &&
           dd[j].group_size > largest_size) {
          largest_group=j;
          largest_size=dd[j].group_size;
        }

      if(largest_group == -1)
        continue;  /* Nothing matched dd[i].hash */

      /* Determine dedupe direction */
      if(dd[i].group_size >= dd[largest_group].group_size)
        src=largest_group, dest=i;
      else
        src=i, dest=largest_group;

      /* Reopen FD if we're conserving FDs */
      if(!dry_run && conserve_fds && dd[dest].fd == -1) {
        if((dd[dest].fd=open(list[dest].path, O_RDONLY|O_NOCTTY)) == -1) {
          perror(list[dest].path);
          dd[dest].ignored=1;
          continue;
        }
      }

      /* Deduplicate all files in group 'src' to file 'dest' */
      num_entries=dd[src].group_size;
      for(j=0,count=0;j < num;j++) {
        if(dd[j].ignored || dd[j].group != src)
          continue;

        /* Deduplicate! */
        if(!dry_run) {
          /* Reopen FD if we're conserving FDs */
          if(conserve_fds && dd[j].fd == -1) {
            if((dd[j].fd=open(list[j].path, O_RDONLY|O_NOCTTY)) == -1) {
              perror(list[j].path);
              dd[j].ignored=1;
              continue;
            }
          }

          dd[j].cached=1;
          dd[dest].cached=1;

          for(cursor=0;cursor < list[j].len;cursor += bytes) {
            bytes=min(list[j].len-cursor, 32*1048576);  // 32MB chunks
            if((len=deduplicate(dd[j].fd, dd[dest].fd, cursor, bytes)) == -1) {
              if(errno == EOPNOTSUPP || errno == EINVAL) {
                if(one_fs) {
                  fprintf(stderr,
                          "%s: Filesystem does not support deduplication. Quitting program.\n",
                          list[j].path);
                  exit(1);
                }
                fprintf(stderr, "%s: Filesystem does not support deduplication\n", list[j].path);

                /* Add device to list of unsupported devices */
                if(!(num_bad_devices % 32)) {
                  if(!(bad_devices=realloc(bad_devices, (num_bad_devices+32)*sizeof(dev_t)))) {
                    perror(command);
                    exit(1);
                  }
                }
                bad_devices[num_bad_devices++]=list[j].dev;
                goto end;  /* We're done with this list */
              } else if(errno != ESTALE)
                fprintf(stderr, "%s >>> %s: %s\n", list[j].path, list[dest].path,
                        strerror(errno));
              break;
            }
          }

          if(conserve_fds) {
            close(dd[j].fd);
            dd[j].fd=-1;
          }

          if(cursor < list[j].len) {
            if(verbose > 1)
              fprintf(stderr, "%s >>> %s: Deduplication failed at offset %llu\n", list[j].path,
                      list[dest].path, (u64)cursor);

            /* Remove hash database entries */
            if((hash=lookup_hash(&list[j])))
              rbtree_unlink_node((NODE *)hash);
            if((hash=lookup_hash(&list[dest])))
              rbtree_unlink_node((NODE *)hash);

            dd[j].group=dest;
            dd[dest].group_size++;
            continue;
          }
        }

        dedupe_files++;

        /* Only add to 'dedupe_bytes' if all group members from 'src' were successfully deduped */
        if(++count == num_entries) {
          dedupe_bytes += list[j].len;
          if(verbose)
            printf("%s >>> %s: %llu byte%s saved\n", list[j].path, list[dest].path,
                   (u64)list[j].len, (list[j].len == 1)?"":"s");
        } else if(verbose)
          printf("%s >>> %s\n", list[j].path, list[dest].path);

        dd[j].group=dest;
        dd[dest].group_size++;
      }

      if(conserve_fds && dd[dest].fd != -1) {
        close(dd[dest].fd);
        dd[dest].fd=-1;
      }

      num_groups--;
      break;  /* Start over again at i=0 */
    }

    /* Stop if we reached the end without deduplicating anything */
    if(i == num)
      break;
  }

  end:

  /* Wrap-up */
  for(i=0;i < num;i++) {
    if(!dd[i].ignored) {
      /* Drop any cache for the files we just scanned */
      if(dd[i].cached) {
        /* If we were conserving FDs, reopen the file (but don't care if it errors out) */
        if(conserve_fds && dd[i].fd == -1)
          dd[i].fd=open(list[i].path, O_RDONLY|O_NOCTTY);

        if(dd[i].fd != -1)
          posix_fadvise(dd[i].fd, 0, list[i].len, POSIX_FADV_DONTNEED);
      }

      /* Close any open file descriptor */
      if(dd[i].fd != -1)
        close(dd[i].fd);
    }

    /* Free the file extent map */
    free(dd[i].fiemap);
  }

  free(dd);
}

// Deduplicate two files such that extents in 'from_fd' are replaced with the extents present in
// 'to_fd', starting at offset 'offset' with length 'len'.
//
// Returns the number of bytes successfully deduplicated, or -1 on error (with errno set).
//
static off_t deduplicate(int from_fd, int to_fd, off_t offset, size_t len)
{
  char buf[sizeof(struct file_dedupe_range)+sizeof(struct file_dedupe_range_info)];
  struct file_dedupe_range *dedupe=(void *)buf;

  dedupe->src_offset=offset;
  dedupe->src_length=len;
  dedupe->dest_count=1;
  dedupe->reserved1=0;
  dedupe->reserved2=0;
  dedupe->info[0].dest_fd=from_fd;
  dedupe->info[0].dest_offset=offset;
  dedupe->info[0].bytes_deduped=0;
  dedupe->info[0].status=0;
  dedupe->info[0].reserved=0;

  if(ioctl(to_fd, FIDEDUPERANGE, dedupe) == -1)
    return -1;

  if(dedupe->info[0].status < 0) {
    errno=-dedupe->info[0].status;
    return -1;
  }

  if(dedupe->info[0].status == FILE_DEDUPE_RANGE_DIFFERS) {
    errno=ESTALE;
    return -1;
  }

  return len;
}


/**** Hash Table Routines ************************************************************************/

static char write_buf[65536], *write_ptr;
static int write_fd;
static int write_errno;
static int write_count;

struct hash_db_header {
  u32 magic;
  u32 version;
};

struct hash_db_entry {
  u64 dev;
  u64 inode;
  u64 mtime;
  u64 len;
  u64 hash;
};

/* Little/big-endian byte conversions */
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
# define le32(x) ((u32)(x))
# define le64(x) ((u64)(x))
#else
# define le32(x) __builtin_bswap32(x)
# define le64(x) __builtin_bswap64(x)
#endif

static struct hash_entry *lookup_hash(struct file_entry *file)
{
  struct hash_entry *n=(struct hash_entry *)root;

  while(n) {
    if(n->dev == file->dev && n->inode == file->inode)
      return n;
    if(file->inode < n->inode ||
       (file->inode == n->inode && file->dev < n->dev))
      n=(struct hash_entry *)(n->node.left);
    else
      n=(struct hash_entry *)(n->node.right);
  }

  return NULL;  /* Hash entry not found */
}

static bool hash_cmp(NODE *ins, NODE *n)
{
  struct hash_entry *f_new=(void *)ins, *f_n=(void *)n;
  
  return (f_new->inode < f_n->inode ||
          (f_new->inode == f_n->inode && f_new->dev < f_n->dev));
}

static void read_hash_db(char *filename)
{
  char buf[1024*sizeof(struct hash_db_entry)];
  struct hash_db_header header;
  struct hash_db_entry *db=(void *)buf;
  struct hash_entry *entry;
  int i, fd, len, count, total=0;

  if((fd=open(filename, O_RDONLY|O_NOCTTY)) == -1)
    return;

  if(read(fd, &header, sizeof(header)) != sizeof(header) ||
     le32(header.magic) != HASH_MAGIC || le32(header.version) != HASH_VERSION) {
    close(fd);
    return;
  }

  while((len=read(fd, buf+total, sizeof(buf)-total)) > 0) {
    total += len;
    for(i=0,count=0;i < total/sizeof(*db);i++) {
      entry=alloc_hash_entry();
      entry->dev=le64(db[i].dev);
      entry->inode=le64(db[i].inode);
      entry->mtime=le64(db[i].mtime);
      entry->len=le64(db[i].len);
      entry->hash=le64(db[i].hash);
      rbtree_link_node((NODE *)entry, hash_cmp);
      count += sizeof(*db);
    }

    memmove(buf, buf+count, total-count);
    total -= count;
  }

  if(len == -1)
    perror(filename);

  close(fd);
}

static void write_hash_db(char *filename)
{
  struct hash_db_header *header;

  if((write_fd=open(filename, O_WRONLY|O_CREAT|O_TRUNC|O_NOCTTY, 0666)) == -1) {
    fprintf(stderr, "Error opening %s: %s\n", filename, strerror(errno));
    return;
  }

  /* Write file header */
  write_ptr=write_buf;
  header=(void *)write_ptr;
  header->magic=le32(HASH_MAGIC);
  header->version=le32(HASH_VERSION);
  write_ptr += sizeof(*header);

  /* Write hash database tree */
  if(root)
    rbtree_walk(root, write_hash_entry);

  if(!flush_writes()) {
    fprintf(stderr, "Error writing to %s: %s\n", filename, strerror(write_errno));
    close(write_fd);
    unlink(filename);
    return;
  }

  close(write_fd);

  if(verbose > 2)
    printf("Wrote %d hash entr%s to %s\n", write_count, (write_count == 1)?"y":"ies", filename);
}

static void write_hash_entry(NODE *n)
{
  struct hash_db_entry *db=(void *)write_ptr;
  struct hash_entry *entry=(void *)n;

  db->dev=le64(entry->dev);
  db->inode=le64(entry->inode);
  db->mtime=le64(entry->mtime);
  db->len=le64(entry->len);
  db->hash=le64(entry->hash);
  write_ptr += sizeof(*db);
  write_count++;

  if(write_ptr+sizeof(*db) > write_buf+sizeof(write_buf))
    flush_writes();
}

static bool flush_writes()
{
  char *p=write_buf;
  int ret=0, len;

  if(write_errno)
    goto out;

  while(p < write_ptr) {
    if((len=write(write_fd, p, write_ptr-p)) < 1) {
      if(!len)
        write_errno=EPROTO;
      else
        write_errno=errno;
      goto out;
    }
    p += len;
  }

  ret=1;

  out:

  write_ptr=write_buf;
  return ret;
}

// Read and hash file pointed to by 'fd' with size 'size', returning the 64-bit hash value in
// 'hash'. Returns 1 on success, or 0 on error (with errno set).
//
static bool hash_file(int fd, off_t size, XXH64_hash_t *hash)
{
  static char buf[131072];  // This buffer is used frequently; make it a static address in memory

  off_t cursor=0, len;
  int bytes;

  /* Tell the kernel we expect to read the file sequentially */
  posix_fadvise(fd, 0, size, POSIX_FADV_SEQUENTIAL);

  XXH64_reset(hash_state, 0);  // Initialize state with seed 0

  while(cursor < size) {
    bytes=min(sizeof(buf), size-cursor);
    if((len=pread(fd, buf, bytes, cursor)) < 1) {
      if(!len)
        errno=EPROTO;
      return 0;
    }

    XXH64_update(hash_state, buf, len);
    cursor += len;
  }

  *hash=XXH64_digest(hash_state);
  return 1;
}


/**** Memory Management **************************************************************************/

static void *free_list;

static struct hash_entry *alloc_hash_entry()
{
  static void *heap;
  static int heap_idx, heap_total;
  void *ptr;

  /* Pop next pointer off of the free list */
  if(free_list) {
    ptr=free_list;
    free_list=*(void **)free_list;
    return ptr;
  }

  if(heap_idx == heap_total) {
    /* Allocate a new heap */
    if(!(heap=malloc(HEAP_ALLOC_STEP))) {
      perror(command);
      exit(1);
    }
    heap_total=HEAP_ALLOC_STEP/sizeof(struct hash_entry);
    heap_idx=0;
  }

  /* Return new unused pointer from the heap */
  return heap+(heap_idx++ * sizeof(struct hash_entry));
}

static void free_hash_entry(void *ptr)
{
  *(void **)ptr=free_list;
  free_list=ptr;
}


/**** Red-Black Tree Operations ******************************************************************/

#define SET_PARENT(n,p) ({ NODE *_n=n; _n->parent_color=(_n->parent_color & 1) | \
                           ((uintptr_t)(p)); })
#define IS_BLACK(n)     ({ NODE *_n=n; (!_n || !(_n->parent_color & 1)); })
#define IS_RED(n)       ({ NODE *_n=n; (_n && (_n->parent_color & 1)); })
#define SET_BLACK(n)    ({ (n)->parent_color &= ~(uintptr_t)1; })
#define SET_RED(n)      ({ (n)->parent_color |= 1; })

#define parent(n) ((NODE *)((n)->parent_color & ~(uintptr_t)1))

#define grandparent(n) parent(parent(n))

#define sibling(n) ({ \
  NODE *_n=n, *_p=parent(_n); \
  (_n == _p->left) ? _p->right : _p->left; \
})

#define uncle(n) sibling(parent(n))

static void replace_node(NODE *old, NODE *ins)
{
  if(!parent(old))
    root=ins;
  else if(old == parent(old)->left)
    parent(old)->left=ins;
  else
    parent(old)->right=ins;

  if(ins)
    SET_PARENT(ins, parent(old));
}

static void rotate_left(NODE *n)
{
  NODE *x=n->right;

  replace_node(n, x);
  n->right=x->left;
  if(x->left)
    SET_PARENT(x->left, n);
  x->left=n;
  SET_PARENT(n, x);
}

static void rotate_right(NODE *n)
{
  NODE *x=n->left;

  replace_node(n, x);
  n->left=x->right;
  if(x->right)
    SET_PARENT(x->right, n);
  x->right=n;
  SET_PARENT(n, x);
}

static void insert_node(NODE *n)
{
  if(IS_BLACK(parent(n)))
    return;

  if(IS_RED(uncle(n))) {
    SET_BLACK(parent(n));
    SET_BLACK(uncle(n));
    if(!parent(grandparent(n)))
      SET_BLACK(grandparent(n));
    else {
      SET_RED(grandparent(n));
      insert_node(grandparent(n));
    }
    return;
  }

  if(n == parent(n)->right && parent(n) == grandparent(n)->left) {
    rotate_left(parent(n));
    n=n->left;
  } else if(n == parent(n)->left && parent(n) == grandparent(n)->right) {
    rotate_right(parent(n));
    n=n->right;
  }

  SET_BLACK(parent(n));
  SET_RED(grandparent(n));
  if(n == parent(n)->left && parent(n) == grandparent(n)->left)
    rotate_right(grandparent(n));
  else
    rotate_left(grandparent(n));
}

// Link node 'ins' into the Red-Black tree, and reposition all adjacent nodes accordingly.
//
static void rbtree_link_node(NODE *ins, bool (*node_cmp)(NODE *ins, NODE *n))
{
  NODE *n;

  ins->left=ins->right=NULL;

  if(unlikely(!root)) {
    root=ins;
    SET_PARENT(ins, NULL);
    SET_BLACK(ins);
    return;
  }

  n=root;
  while(1) {
    if(node_cmp(ins, n)) {
      if(!n->left) {
        n->left=ins;
        break;
      }
      n=n->left;
    } else {
      if(!n->right) {
        n->right=ins;
        break;
      }
      n=n->right;
    }
  }

  SET_PARENT(ins, n);
  SET_RED(ins);
  insert_node(ins);
}

static void delete_node(NODE *n)
{
  if(IS_RED(sibling(n))) {
    SET_RED(parent(n));
    SET_BLACK(sibling(n));
    if(n == parent(n)->left)
      rotate_left(parent(n));
    else
      rotate_right(parent(n));
  }

  if(IS_BLACK(parent(n)) &&
     IS_BLACK(sibling(n)) &&
     IS_BLACK(sibling(n)->left) &&
     IS_BLACK(sibling(n)->right)) {
    SET_RED(sibling(n));
    if(grandparent(n))
      delete_node(parent(n));
    return;
  }

  if(IS_RED(parent(n)) &&
     IS_BLACK(sibling(n)) &&
     IS_BLACK(sibling(n)->left) &&
     IS_BLACK(sibling(n)->right)) {
    SET_RED(sibling(n));
    SET_BLACK(parent(n));
    return;
  }

  if(n == parent(n)->left &&
     IS_BLACK(sibling(n)) &&
     IS_RED(sibling(n)->left) &&
     IS_BLACK(sibling(n)->right)) {
    SET_RED(sibling(n));
    SET_BLACK(sibling(n)->left);
    rotate_right(sibling(n));
  } else if(n == parent(n)->right &&
            IS_BLACK(sibling(n)) &&
            IS_RED(sibling(n)->right) &&
            IS_BLACK(sibling(n)->left)) {
    SET_RED(sibling(n));
    SET_BLACK(sibling(n)->right);
    rotate_left(sibling(n));
  }
  if(IS_BLACK(parent(n)))
    SET_BLACK(sibling(n));
  else
    SET_RED(sibling(n));
  SET_BLACK(parent(n));

  if(n == parent(n)->left) {
    SET_BLACK(sibling(n)->right);
    rotate_left(parent(n));
  } else {
    SET_BLACK(sibling(n)->left);
    rotate_right(parent(n));
  }
}

// Unlink node 'n' from the Red-Black tree, and reposition all adjacent nodes accordingly.
//
static void rbtree_unlink_node(NODE *n)
{
  NODE *child, *orig=NULL;

  /* If the node has 2 children, then delete its inorder predecessor instead (and remember this) */
  if(n->left && n->right) {
    orig=n;
    for(n=n->left;n->right;n=n->right);
  }

  child=n->right ?: n->left;
  if(IS_BLACK(n)) {
    if(IS_BLACK(child))
      SET_BLACK(n);
    else
      SET_RED(n);

    if(parent(n))
      delete_node(n);
  }

  replace_node(n, child);

  /* Root is always black */
  if(!parent(n) && child)
    SET_BLACK(child);

  /* If we deleted the predecessor instead, link it in 'orig's place */
  if(orig) {
    replace_node(orig, n);
    n->left=orig->left;
    n->right=orig->right;
    if(n->left)
      SET_PARENT(n->left, n);
    if(n->right)
      SET_PARENT(n->right, n);
    if(IS_BLACK(orig))
      SET_BLACK(n);
    else
      SET_RED(n);
  }
}

static void rbtree_walk(NODE *n, void (*node_callback)(NODE *n))
{
  if(n->left)
    rbtree_walk(n->left, node_callback);

  node_callback(n);

  if(n->right)
    rbtree_walk(n->right, node_callback);
}
