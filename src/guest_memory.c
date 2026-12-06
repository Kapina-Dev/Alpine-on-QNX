#include "linuxemu.h"
#include "guest_futex_table.h"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

struct load_segment {
    uintptr_t map_start;
    size_t map_length;
    int final_protection;
};

static struct load_segment load_segments[MAX_LOAD_SEGMENTS];
static size_t load_segment_count;
static uintptr_t page_size;
static uintptr_t current_break;
static uintptr_t minimum_break;
static uintptr_t break_mapping_end;

/* The mapping registry.  runtime_mappings holds what the guest mapped at
   run time (mmap, brk, the main stack) and is what the runtime queries
   below answer from; load_views holds the ELF loader's segments, for
   /proc/self/maps only.  Each entry has two parts:
   - the kind bits (executable, anonymous, readwrite) the patching and JIT
     logic query, unchanged in meaning: they are what the callers passed;
   - the identity /proc/self/maps prints: Linux's permissions (r=4 w=2
     x=1), shared/growsdown, and for a file mapping its dev, inode,
     offset and name.
   Names are interned in name_table and referenced by index; a name nothing
   references is freed after every change (collect_names_locked), so churn
   doesn't grow it.  Everything is under runtime_mapping_lock. */
#define MAX_RUNTIME_MAPPINGS 8192
#define MAX_LOAD_VIEWS (MAX_LOAD_SEGMENTS * 6)
#define MAPPING_FILE 1u        /* backed by a file: dev/inode/offset/name */
#define MAPPING_SHARED 2u
#define MAPPING_GROWSDOWN 4u   /* the main stack: never merges */
/* MAP_SHARED|MAP_ANONYMOUS.  Its futex key must be unique device-wide and
   the same in a fork child, which copies this table: dev holds the
   creating process's QNX pid, inode its start time (low 32 bits, high
   word) and a per-process serial (low word).  /proc/self/maps shows 0 for
   both. */
#define MAPPING_SHARED_ANON 8u
struct runtime_mapping {
    uintptr_t start;
    uintptr_t end;
    uint64_t offset;
    uint64_t inode;
    uint32_t dev;
    int32_t name;            /* name_table index, -1 for none */
    unsigned char executable;
    unsigned char anonymous; /* private anonymous memory, not file backed */
    unsigned char readwrite; /* protection is exactly PROT_READ | PROT_WRITE */
    unsigned char perms;     /* r=4 w=2 x=1 */
    unsigned char flags;     /* MAPPING_* */
};

struct mapping_table {
    struct runtime_mapping *items;
    size_t count;
    size_t capacity;
    int compare_kinds;  /* entries merge only with equal kind bits */
};

static struct runtime_mapping runtime_mapping_items[MAX_RUNTIME_MAPPINGS];
static struct runtime_mapping load_view_items[MAX_LOAD_VIEWS];
static struct runtime_mapping runtime_mapping_scratch[MAX_RUNTIME_MAPPINGS + 2];
static struct mapping_table runtime_table = {
    runtime_mapping_items, 0, MAX_RUNTIME_MAPPINGS, 1
};
static struct mapping_table load_table = {
    load_view_items, 0, MAX_LOAD_VIEWS, 0
};
static pthread_mutex_t runtime_mapping_lock = PTHREAD_MUTEX_INITIALIZER;

/* One interned name: "guest\0host\0" in one block. */
struct mapping_name {
    char *text;
    unsigned char marked;
};
static struct mapping_name *name_table;
static size_t name_capacity;
static uint32_t shared_anon_serial;

static int ranges_overlap(uintptr_t first_start, uintptr_t first_end,
    uintptr_t second_start, uintptr_t second_end)
{
    return first_start < second_end && second_start < first_end;
}

static int validate_load_range(uintptr_t start, uintptr_t end)
{
    size_t i;

    if (start < GUEST_MIN_ADDRESS || end <= start || end > GUEST_MAX_ADDRESS) {
        errno = ENOEXEC;
        return -1;
    }
    for (i = 0; i < load_segment_count; ++i) {
        uintptr_t existing_end = load_segments[i].map_start +
            load_segments[i].map_length;
        if (ranges_overlap(start, end, load_segments[i].map_start,
                existing_end)) {
            errno = ENOEXEC;
            return -1;
        }
    }
    return 0;
}

static int protection_from_flags(Elf32_Word flags)
{
    int protection = PROT_NONE;

    if ((flags & PF_R) != 0) protection |= PROT_READ;
    if ((flags & PF_W) != 0) protection |= PROT_WRITE;
    if ((flags & PF_X) != 0) protection |= PROT_EXEC;
    return protection;
}

int guest_memory_initialize(long host_page_size)
{
    if (host_page_size <= 0 ||
        ((uintptr_t)host_page_size & ((uintptr_t)host_page_size - 1u)) != 0) {
        errno = EINVAL;
        return -1;
    }
    page_size = (uintptr_t)host_page_size;
    return 0;
}

static void record_load_views(uintptr_t map_start, uintptr_t segment_start,
    uintptr_t map_end, const Elf32_Phdr *header,
    const struct guest_mapping_source *source);
static int table_replace_locked(struct mapping_table *table, uintptr_t start,
    uintptr_t end, const struct runtime_mapping *replacement);

int guest_memory_map_load_segment(int fd, const Elf32_Phdr *header,
    uintptr_t load_bias, off_t file_size,
    const struct guest_mapping_source *source)
{
    uintptr_t segment_start;
    uintptr_t segment_end;
    uintptr_t map_start;
    uintptr_t map_end;
    void *mapping;

    if (header->p_memsz < header->p_filesz || file_size < 0 ||
        (header->p_filesz != 0 &&
            ((uint64_t)header->p_offset > (uint64_t)file_size ||
            (uint64_t)header->p_filesz >
                (uint64_t)file_size - (uint64_t)header->p_offset)) ||
        load_bias > UINTPTR_MAX - (uintptr_t)header->p_vaddr) {
        errno = ENOEXEC;
        return -1;
    }
    segment_start = load_bias + (uintptr_t)header->p_vaddr;
    if ((uintptr_t)header->p_memsz > UINTPTR_MAX - segment_start) {
        errno = ENOEXEC;
        return -1;
    }
    segment_end = segment_start + header->p_memsz;
    map_start = align_down(segment_start, page_size);
    if (segment_end > UINTPTR_MAX - (page_size - 1u)) {
        errno = ENOEXEC;
        return -1;
    }
    map_end = align_up(segment_end, page_size);
    if (validate_load_range(map_start, map_end) != 0) {
        return -1;
    }
    if (load_segment_count == ARRAY_COUNT(load_segments)) {
        errno = E2BIG;
        return -1;
    }

    mapping = mmap((void *)map_start, map_end - map_start,
        PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (mapping == MAP_FAILED) {
        return -1;
    }
    if ((uintptr_t)mapping != map_start) {
        munmap(mapping, map_end - map_start);
        errno = EEXIST;
        return -1;
    }

    if (header->p_filesz != 0 &&
        read_exact_at(fd, (void *)segment_start, header->p_filesz,
            (off64_t)header->p_offset) != 0) {
        int saved_errno = errno;
        munmap(mapping, map_end - map_start);
        errno = saved_errno;
        return -1;
    }
    if (header->p_memsz > header->p_filesz) {
        memset((void *)(segment_start + header->p_filesz), 0,
            header->p_memsz - header->p_filesz);
    }
    if (segment_start != map_start) {
        memset((void *)map_start, 0, segment_start - map_start);
    }

    load_segments[load_segment_count].map_start = map_start;
    load_segments[load_segment_count].map_length = map_end - map_start;
    load_segments[load_segment_count].final_protection =
        protection_from_flags(header->p_flags);
    load_segment_count++;
    record_load_views(map_start, segment_start, map_end, header, source);
    return 0;
}

int guest_memory_finalize(void)
{
    size_t i;

    for (i = 0; i < load_segment_count; ++i) {
        if (mprotect((void *)load_segments[i].map_start,
                load_segments[i].map_length,
                load_segments[i].final_protection) != 0) {
            return -1;
        }
        if ((load_segments[i].final_protection & PROT_EXEC) != 0 &&
            msync((void *)load_segments[i].map_start,
                load_segments[i].map_length,
                MS_INVALIDATE_ICACHE) != 0) {
            return -1;
        }
    }
    return 0;
}

int guest_memory_is_executable(uintptr_t address, size_t length)
{
    size_t i;

    if (length > UINTPTR_MAX - address) return 0;
    for (i = 0; i < load_segment_count; ++i) {
        uintptr_t end = load_segments[i].map_start +
            load_segments[i].map_length;
        if ((load_segments[i].final_protection & PROT_EXEC) != 0 &&
            address >= load_segments[i].map_start && address + length <= end) {
            return 1;
        }
    }
    for (i = 0; i < runtime_table.count; ++i)
        if (runtime_table.items[i].executable &&
            address >= runtime_table.items[i].start &&
            address + length <= runtime_table.items[i].end) {
            return 1;
        }
    return 0;
}

size_t guest_memory_segment_count(void)
{
    return load_segment_count;
}

void guest_memory_rollback(size_t segment_count)
{
    while (load_segment_count > segment_count) {
        struct load_segment *segment = &load_segments[load_segment_count - 1];
        munmap((void *)segment->map_start, segment->map_length);
        pthread_mutex_lock(&runtime_mapping_lock);
        (void)table_replace_locked(&load_table, segment->map_start,
            segment->map_start + segment->map_length, 0);
        pthread_mutex_unlock(&runtime_mapping_lock);
        memset(segment, 0, sizeof(*segment));
        load_segment_count--;
    }
}

static unsigned char perms_from_protection(int protection)
{
    unsigned char perms = 0;
    if ((protection & PROT_READ) != 0) perms |= 4u;
    if ((protection & PROT_WRITE) != 0) perms |= 2u;
    if ((protection & PROT_EXEC) != 0) perms |= 1u;
    return perms;
}

static int has_offset(const struct runtime_mapping *mapping)
{
    return (mapping->flags & (MAPPING_FILE | MAPPING_SHARED_ANON)) != 0;
}

/* Linux's vma merge test on the identity: same permissions and flags, and
   the same file at a contiguous offset, or both private anonymous.  The
   stack (VM_GROWSDOWN) merges with nothing. */
static int identity_mergeable(const struct runtime_mapping *first,
    const struct runtime_mapping *second)
{
    if (first->end != second->start || first->perms != second->perms ||
        first->flags != second->flags ||
        (first->flags & MAPPING_GROWSDOWN) != 0) return 0;
    if (has_offset(first))
        return first->dev == second->dev && first->inode == second->inode &&
            first->name == second->name &&
            first->offset + (uint64_t)(first->end - first->start) ==
                second->offset;
    return (first->flags & MAPPING_SHARED) == 0;
}

static int table_mergeable(const struct mapping_table *table,
    const struct runtime_mapping *first, const struct runtime_mapping *second)
{
    if (table->compare_kinds &&
        (first->executable != second->executable ||
         first->anonymous != second->anonymous ||
         first->readwrite != second->readwrite)) return 0;
    return identity_mergeable(first, second);
}

/* The part [start, end) of mapping, its file offset moved along. */
static struct runtime_mapping mapping_piece(const struct runtime_mapping *mapping,
    uintptr_t start, uintptr_t end)
{
    struct runtime_mapping piece = *mapping;
    if (has_offset(mapping))
        piece.offset = mapping->offset + (uint64_t)(start - mapping->start);
    piece.start = start;
    piece.end = end;
    return piece;
}

/* Frees every name no entry of either table references. */
static void collect_names_locked(void)
{
    size_t i;
    for (i = 0; i < name_capacity; ++i) name_table[i].marked = 0;
    for (i = 0; i < runtime_table.count; ++i)
        if (runtime_table.items[i].name >= 0)
            name_table[runtime_table.items[i].name].marked = 1;
    for (i = 0; i < load_table.count; ++i)
        if (load_table.items[i].name >= 0)
            name_table[load_table.items[i].name].marked = 1;
    for (i = 0; i < name_capacity; ++i)
        if (name_table[i].text != 0 && !name_table[i].marked) {
            free(name_table[i].text);
            memset(&name_table[i], 0, sizeof(name_table[i]));
        }
}

/* The index of the interned (guest, host) name, or -1 when out of memory
   (the mapping is then listed without a name). */
static int32_t intern_name_locked(const char *guest, const char *host)
{
    size_t guest_length = strlen(guest);
    size_t host_length = strlen(host);
    size_t i;
    size_t free_slot = name_capacity;
    char *text;

    for (i = 0; i < name_capacity; ++i) {
        const char *existing = name_table[i].text;
        if (existing == 0) {
            if (free_slot == name_capacity) free_slot = i;
            continue;
        }
        if (strcmp(existing, guest) == 0 &&
            strcmp(existing + strlen(existing) + 1, host) == 0)
            return (int32_t)i;
    }
    if (free_slot == name_capacity) {
        size_t capacity = name_capacity == 0 ? 16 : 2 * name_capacity;
        struct mapping_name *grown;
        if (capacity > INT32_MAX) return -1;
        grown = realloc(name_table, capacity * sizeof(*grown));
        if (grown == 0) return -1;
        memset(grown + name_capacity, 0,
            (capacity - name_capacity) * sizeof(*grown));
        name_table = grown;
        name_capacity = capacity;
    }
    text = malloc(guest_length + host_length + 2);
    if (text == 0) return -1;
    memcpy(text, guest, guest_length + 1);
    memcpy(text + guest_length + 1, host, host_length + 1);
    memset(&name_table[free_slot], 0, sizeof(name_table[free_slot]));
    name_table[free_slot].text = text;
    return (int32_t)free_slot;
}

static int runtime_range_owned_locked(uintptr_t start, uintptr_t end)
{
    uintptr_t cursor = start;
    while (cursor < end) {
        uintptr_t covered_end = cursor;
        size_t i;
        for (i = 0; i < runtime_table.count; ++i)
            if (runtime_table.items[i].start <= cursor &&
                runtime_table.items[i].end > covered_end)
                covered_end = runtime_table.items[i].end;
        if (covered_end == cursor) return 0;
        cursor = covered_end;
    }
    return 1;
}

/* Removes [start, end) from table and, with replacement, records it there:
   pieces of entries cut by the range keep their identity (a file piece's
   offset moves with it), and neighbours merge as table_mergeable says.
   0, or -1 when the table would overflow (nothing changes). */
static int table_replace_locked(struct mapping_table *table, uintptr_t start,
    uintptr_t end, const struct runtime_mapping *replacement)
{
    size_t replacement_count = 0;
    size_t compacted_count = 0;
    size_t i;
    int result = 0;

    for (i = 0; i < table->count; ++i) {
        const struct runtime_mapping *old = &table->items[i];
        if (!ranges_overlap(start, end, old->start, old->end))
            runtime_mapping_scratch[replacement_count++] = *old;
        else {
            if (old->start < start)
                runtime_mapping_scratch[replacement_count++] =
                    mapping_piece(old, old->start, start);
            if (old->end > end)
                runtime_mapping_scratch[replacement_count++] =
                    mapping_piece(old, end, old->end);
        }
    }
    if (replacement != 0)
        runtime_mapping_scratch[replacement_count++] = *replacement;
    for (i = 1; i < replacement_count; ++i) {
        struct runtime_mapping item = runtime_mapping_scratch[i];
        size_t position = i;
        while (position != 0 &&
            runtime_mapping_scratch[position - 1].start > item.start) {
            runtime_mapping_scratch[position] =
                runtime_mapping_scratch[position - 1];
            position--;
        }
        runtime_mapping_scratch[position] = item;
    }
    for (i = 0; i < replacement_count; ++i) {
        if (compacted_count != 0 &&
            table_mergeable(table, &runtime_mapping_scratch[compacted_count - 1],
                &runtime_mapping_scratch[i])) {
            runtime_mapping_scratch[compacted_count - 1].end =
                runtime_mapping_scratch[i].end;
        } else {
            runtime_mapping_scratch[compacted_count++] =
                runtime_mapping_scratch[i];
        }
    }
    if (compacted_count > table->capacity) result = -1;
    else {
        memcpy(table->items, runtime_mapping_scratch,
            compacted_count * sizeof(*table->items));
        table->count = compacted_count;
    }
    collect_names_locked();
    return result;
}

int guest_memory_source_from_fd(int fd, const char *host_path,
    struct guest_mapping_source *source)
{
    struct stat64 status;

    /* host_path may be source->host_path itself. */
    source->dev = 0;
    source->inode = 0;
    source->guest_path[0] = '\0';
    if (host_path == 0 || strlen(host_path) >= sizeof(source->host_path))
        source->host_path[0] = '\0';
    else if (host_path != source->host_path)
        strcpy(source->host_path, host_path);
    if (fstat64(fd, &status) != 0) return -1;
    source->dev = (uint32_t)status.st_dev;
    source->inode = (uint64_t)status.st_ino;
    if (source->host_path[0] == '\0') return 0;
    host_path = source->host_path;
    if (guest_path_from_host(host_path, source->guest_path,
            sizeof(source->guest_path)) != 0) {
        /* Unlinked already: its directory still resolves. */
        char directory[PATH_MAX];
        const char *slash = strrchr(host_path, '/');
        size_t length;
        source->guest_path[0] = '\0';
        if (slash == 0 || slash == host_path ||
            (size_t)(slash - host_path) >= sizeof(directory)) return 0;
        memcpy(directory, host_path, (size_t)(slash - host_path));
        directory[slash - host_path] = '\0';
        if (guest_path_from_host(directory, source->guest_path,
                sizeof(source->guest_path)) != 0) {
            source->guest_path[0] = '\0';
            return 0;
        }
        length = strlen(source->guest_path);
        if (length == 1) length = 0;   /* the root: "/" + name */
        if (length + strlen(slash) + 1 > sizeof(source->guest_path)) {
            source->guest_path[0] = '\0';
            return 0;
        }
        strcpy(source->guest_path + length, slash);
    }
    return 0;
}

/* The identity part of an entry; kind bits are left 0.  creator_pid and
   creator_start name this process for a shared anonymous mapping. */
static void set_identity_locked(struct runtime_mapping *mapping,
    int protection, int shared, uint64_t offset,
    const struct guest_mapping_source *source, uint32_t creator_pid,
    uint32_t creator_start)
{
    mapping->perms = perms_from_protection(protection);
    mapping->flags = shared ? MAPPING_SHARED : 0u;
    mapping->name = -1;
    if (source != 0) {
        mapping->flags |= MAPPING_FILE;
        mapping->dev = source->dev;
        mapping->inode = source->inode;
        mapping->offset = offset;
        if (source->guest_path[0] != '\0')
            mapping->name = intern_name_locked(source->guest_path,
                source->host_path);
    } else if (shared) {
        /* Each shared anonymous mapping is its own object (Linux: a fresh
           shmem file), so separate ones never merge. */
        mapping->flags |= MAPPING_SHARED_ANON;
        mapping->dev = creator_pid;
        mapping->inode = (uint64_t)creator_start << 32 | ++shared_anon_serial;
    }
}

int guest_memory_runtime_map_identity(uintptr_t address, size_t length,
    int executable, int anonymous, int readwrite, int protection, int shared,
    uint64_t offset, const struct guest_mapping_source *source)
{
    struct runtime_mapping mapping;
    uint32_t creator_pid = 0, creator_start = 0;
    int result = 0;
    if (length == 0 || length > UINTPTR_MAX - address) {
        errno = EINVAL;
        return -1;
    }
    if (shared && source == 0) {
        /* Read outside the lock: the first read in a process image opens
           /proc (cached after that). */
        pid_t self = getpid();
        creator_pid = (uint32_t)self;
        creator_start = (uint32_t)guest_process_identity(self);
    }
    memset(&mapping, 0, sizeof(mapping));
    mapping.start = address;
    mapping.end = address + length;
    mapping.executable = executable != 0;
    mapping.anonymous = anonymous != 0;
    mapping.readwrite = readwrite != 0;
    pthread_mutex_lock(&runtime_mapping_lock);
    set_identity_locked(&mapping, protection, shared, offset, source,
        creator_pid, creator_start);
    if (table_replace_locked(&runtime_table, mapping.start, mapping.end,
            &mapping) != 0) {
        errno = ENOMEM;
        result = -1;
    }
    pthread_mutex_unlock(&runtime_mapping_lock);
    return result;
}

int guest_memory_runtime_map_kind(uintptr_t address, size_t length,
    int executable, int anonymous, int readwrite)
{
    return guest_memory_runtime_map_identity(address, length, executable,
        anonymous, readwrite,
        PROT_READ | PROT_WRITE | (executable ? PROT_EXEC : 0), 0, 0, 0);
}

int guest_memory_runtime_map(uintptr_t address, size_t length, int executable)
{
    return guest_memory_runtime_map_kind(address, length, executable, 0, 0);
}

int guest_memory_runtime_map_stack(uintptr_t address, size_t length)
{
    struct runtime_mapping mapping;
    int result = 0;
    if (length == 0 || length > UINTPTR_MAX - address) {
        errno = EINVAL;
        return -1;
    }
    memset(&mapping, 0, sizeof(mapping));
    mapping.start = address;
    mapping.end = address + length;
    mapping.perms = perms_from_protection(PROT_READ | PROT_WRITE);
    mapping.flags = MAPPING_GROWSDOWN;
    mapping.name = -1;
    pthread_mutex_lock(&runtime_mapping_lock);
    if (table_replace_locked(&runtime_table, mapping.start, mapping.end,
            &mapping) != 0) {
        errno = ENOMEM;
        result = -1;
    }
    pthread_mutex_unlock(&runtime_mapping_lock);
    return result;
}

/* Re-records [address, address + length) with a new protection, keeping each
   piece's anonymous/file kind and identity. Returns 1 if the range is not
   wholly tracked. */
int guest_memory_runtime_protect(uintptr_t address, size_t length,
    int protection)
{
    uintptr_t end;
    uintptr_t cursor;
    int result = 0;
    if (length == 0 || length > UINTPTR_MAX - address) {
        errno = EINVAL;
        return -1;
    }
    end = address + length;
    pthread_mutex_lock(&runtime_mapping_lock);
    if (!runtime_range_owned_locked(address, end)) {
        pthread_mutex_unlock(&runtime_mapping_lock);
        return 1;
    }
    cursor = address;
    while (cursor < end) {
        size_t i;
        uintptr_t piece_end = end;
        struct runtime_mapping piece;
        for (i = 0; i < runtime_table.count; ++i)
            if (runtime_table.items[i].start <= cursor &&
                runtime_table.items[i].end > cursor) break;
        if (i == runtime_table.count) {   /* owned_locked said covered */
            errno = ENOMEM;
            result = -1;
            break;
        }
        if (runtime_table.items[i].end < piece_end)
            piece_end = runtime_table.items[i].end;
        piece = mapping_piece(&runtime_table.items[i], cursor, piece_end);
        piece.executable = (protection & PROT_EXEC) != 0;
        piece.readwrite = protection == (PROT_READ | PROT_WRITE);
        piece.perms = perms_from_protection(protection);
        if (table_replace_locked(&runtime_table, cursor, piece_end,
                &piece) != 0) {
            errno = ENOMEM;
            result = -1;
            break;
        }
        cursor = piece_end;
    }
    pthread_mutex_unlock(&runtime_mapping_lock);
    return result;
}

void guest_memory_load_protect(uintptr_t address, size_t length,
    int protection)
{
    uintptr_t end;
    uintptr_t cursor;
    if (length == 0 || length > UINTPTR_MAX - address) return;
    end = address + length;
    pthread_mutex_lock(&runtime_mapping_lock);
    cursor = address;
    while (cursor < end) {
        size_t i;
        uintptr_t next = end;
        for (i = 0; i < load_table.count; ++i) {
            const struct runtime_mapping *view = &load_table.items[i];
            if (view->start <= cursor && view->end > cursor) break;
            if (view->start > cursor && view->start < next)
                next = view->start;
        }
        if (i == load_table.count) {
            cursor = next;
            continue;
        }
        {
            struct runtime_mapping piece;
            uintptr_t piece_end = load_table.items[i].end < end ?
                load_table.items[i].end : end;
            piece = mapping_piece(&load_table.items[i], cursor, piece_end);
            piece.perms = perms_from_protection(protection);
            if (table_replace_locked(&load_table, cursor, piece_end,
                    &piece) != 0) break;
            cursor = piece_end;
        }
    }
    pthread_mutex_unlock(&runtime_mapping_lock);
}

int guest_memory_range_owned(uintptr_t address, size_t length)
{
    uintptr_t end;
    size_t i;
    int owned;
    if (length == 0 || length > UINTPTR_MAX - address) return 0;
    end = address + length;
    for (i = 0; i < load_segment_count; ++i)
        if (address >= load_segments[i].map_start &&
            end <= load_segments[i].map_start + load_segments[i].map_length)
            return 1;
    pthread_mutex_lock(&runtime_mapping_lock);
    owned = runtime_range_owned_locked(address, end);
    pthread_mutex_unlock(&runtime_mapping_lock);
    return owned;
}

/* The end of the read-write run at cursor in table, or cursor. */
static uintptr_t writable_end_locked(const struct mapping_table *table,
    uintptr_t cursor)
{
    size_t i;
    for (i = 0; i < table->count; ++i)
        if (table->items[i].start <= cursor && table->items[i].end > cursor)
            return (table->items[i].perms & 6u) == 6u ?
                table->items[i].end : cursor;
    return cursor;
}

int guest_memory_range_writable(uintptr_t address, size_t length,
    int try_only)
{
    uintptr_t cursor = address, end;
    if (length == 0 || length > UINTPTR_MAX - address) return 0;
    end = address + length;
    if (try_only) {
        if (pthread_mutex_trylock(&runtime_mapping_lock) != 0)
            return -EBUSY;
    } else pthread_mutex_lock(&runtime_mapping_lock);
    while (cursor < end) {
        uintptr_t next = writable_end_locked(&runtime_table, cursor);
        if (next == cursor) next = writable_end_locked(&load_table, cursor);
        if (next == cursor) break;
        cursor = next;
    }
    pthread_mutex_unlock(&runtime_mapping_lock);
    return cursor >= end;
}

int guest_memory_runtime_owned(uintptr_t address, size_t length)
{
    int owned;
    if (length == 0 || length > UINTPTR_MAX - address) return 0;
    pthread_mutex_lock(&runtime_mapping_lock);
    owned = runtime_range_owned_locked(address, address + length);
    pthread_mutex_unlock(&runtime_mapping_lock);
    return owned;
}

/* One wholly tracked run of private anonymous, read-write, non-executable
   memory: the only kind mremap may grow or move. */
int guest_memory_runtime_is_plain(uintptr_t address, size_t length)
{
    uintptr_t end;
    uintptr_t cursor;
    int plain = 1;
    if (length == 0 || length > UINTPTR_MAX - address) return 0;
    end = address + length;
    cursor = address;
    pthread_mutex_lock(&runtime_mapping_lock);
    while (cursor < end) {
        size_t i;
        uintptr_t next = cursor;
        for (i = 0; i < runtime_table.count; ++i)
            if (runtime_table.items[i].start <= cursor &&
                runtime_table.items[i].end > cursor) {
                if (runtime_table.items[i].executable ||
                    !runtime_table.items[i].anonymous ||
                    !runtime_table.items[i].readwrite) plain = 0;
                next = runtime_table.items[i].end;
                break;
            }
        if (next == cursor || !plain) { plain = 0; break; }
        cursor = next;
    }
    pthread_mutex_unlock(&runtime_mapping_lock);
    return plain;
}

int guest_memory_runtime_advice_kind(uintptr_t address, uintptr_t limit,
    uintptr_t *run_end, int *protection)
{
    int kind = GUEST_ADVICE_UNTRACKED;
    uintptr_t next = limit;
    size_t i;
    pthread_mutex_lock(&runtime_mapping_lock);
    for (i = 0; i < runtime_table.count; ++i) {
        const struct runtime_mapping *item = &runtime_table.items[i];
        if (item->start <= address && item->end > address) {
            next = item->end;
            if ((item->flags & (MAPPING_SHARED | MAPPING_SHARED_ANON)) != 0)
                kind = GUEST_ADVICE_SHARED;
            else if (item->anonymous) {
                kind = GUEST_ADVICE_PRIVATE_ANONYMOUS;
                *protection = ((item->perms & 4u) != 0 ? PROT_READ : 0) |
                    ((item->perms & 2u) != 0 ? PROT_WRITE : 0) |
                    ((item->perms & 1u) != 0 ? PROT_EXEC : 0);
            } else kind = GUEST_ADVICE_OTHER;
            break;
        }
        if (item->start > address && item->start < next) next = item->start;
    }
    pthread_mutex_unlock(&runtime_mapping_lock);
    *run_end = next < limit ? next : limit;
    return kind;
}

int guest_memory_runtime_anonymous_at(uintptr_t address, uintptr_t limit,
    uintptr_t *run_end)
{
    uintptr_t cursor = address;
    int first = -1;
    pthread_mutex_lock(&runtime_mapping_lock);
    while (cursor < limit) {
        size_t i;
        int anonymous = 0;
        uintptr_t next = limit;
        for (i = 0; i < runtime_table.count; ++i) {
            if (runtime_table.items[i].start <= cursor &&
                runtime_table.items[i].end > cursor) {
                anonymous = runtime_table.items[i].anonymous;
                next = runtime_table.items[i].end;
                break;
            }
            /* Untracked gap: it runs to the next mapping's start. */
            if (runtime_table.items[i].start > cursor &&
                runtime_table.items[i].start < next)
                next = runtime_table.items[i].start;
        }
        if (i == runtime_table.count) anonymous = 0;
        if (first < 0) first = anonymous;
        else if (anonymous != first) break;
        cursor = next < limit ? next : limit;
    }
    pthread_mutex_unlock(&runtime_mapping_lock);
    *run_end = cursor > address ? cursor : limit;
    return first > 0;
}

void guest_memory_runtime_unmap(uintptr_t address, size_t length)
{
    if (length == 0 || length > UINTPTR_MAX - address) return;
    pthread_mutex_lock(&runtime_mapping_lock);
    table_replace_locked(&runtime_table, address, address + length, 0);
    pthread_mutex_unlock(&runtime_mapping_lock);
}

/* The runtime entry holding address (the table is sorted and disjoint),
   or 0.  Caller holds runtime_mapping_lock. */
static const struct runtime_mapping *runtime_find_locked(uintptr_t address)
{
    size_t low = 0, high = runtime_table.count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        const struct runtime_mapping *mapping = &runtime_table.items[middle];
        if (address < mapping->start) high = middle;
        else if (address >= mapping->end) low = middle + 1;
        else return mapping;
    }
    return 0;
}

int guest_memory_futex_key(uintptr_t address, struct guest_futex_key *key,
    int try_only)
{
    const struct runtime_mapping *mapping;
    int result = 0;
    size_t i;

    if (try_only) {
        if (pthread_mutex_trylock(&runtime_mapping_lock) != 0)
            return -EBUSY;
    } else pthread_mutex_lock(&runtime_mapping_lock);
    mapping = runtime_find_locked(address);
    if (mapping == 0) {
        /* ELF segments are private; anything else is not guest memory. */
        result = -EFAULT;
        for (i = 0; i < load_segment_count; ++i)
            if (address >= load_segments[i].map_start &&
                address - load_segments[i].map_start <
                    load_segments[i].map_length) {
                result = 0;
                break;
            }
    } else if ((mapping->flags & MAPPING_SHARED) != 0) {
        uint64_t offset = mapping->offset +
            (uint64_t)(address - mapping->start);
        memset(key, 0, sizeof(*key));
        if ((mapping->flags & MAPPING_FILE) != 0) {
            /* A file whose fstat failed has no identity: it stays with
               this process, as before shared keys existed. */
            if (mapping->dev != 0 || mapping->inode != 0) {
                key->kind = GUEST_FUTEX_KEY_FILE;
                key->a = mapping->dev;
                key->object = mapping->inode;
                key->offset = offset;
                result = 1;
            }
        } else if ((mapping->flags & MAPPING_SHARED_ANON) != 0) {
            key->kind = GUEST_FUTEX_KEY_ANON;
            key->a = mapping->dev;
            key->b = (uint32_t)(mapping->inode >> 32);
            key->object = (uint32_t)mapping->inode;
            key->offset = offset;
            result = 1;
        }
    }
    pthread_mutex_unlock(&runtime_mapping_lock);
    return result;
}

void guest_memory_after_fork(void)
{
    pthread_mutex_t fresh_lock = PTHREAD_MUTEX_INITIALIZER;
    runtime_mapping_lock = fresh_lock;
}

/* A merged view copied out under runtime_mapping_lock: the mapping and its
   name's "guest\0host\0" block, so the stat64 checks and visit run with no
   lock held (a stat on a slow or stuck path must not stall mmap). */
struct view_snapshot {
    struct runtime_mapping mapping;
    char *text;                  /* malloc'd name block, 0 for none */
};

/* One stat64 answer per distinct (name, dev, inode) in a call. */
struct deleted_answer {
    int32_t name;
    uint32_t dev;
    uint64_t inode;
    int deleted;
};

/* " (deleted)" is due when the name's host path no longer reaches the
   mapped file (dev and inode). */
static int snapshot_deleted(const struct view_snapshot *view,
    struct deleted_answer **answers, size_t *count, size_t *capacity)
{
    const struct runtime_mapping *mapping = &view->mapping;
    const char *host = view->text + strlen(view->text) + 1;
    struct stat64 status;
    size_t i;
    int deleted;

    for (i = 0; i != *count; ++i)
        if ((*answers)[i].name == mapping->name &&
            (*answers)[i].dev == mapping->dev &&
            (*answers)[i].inode == mapping->inode)
            return (*answers)[i].deleted;
    deleted = host[0] != '\0' &&
        (stat64(host, &status) != 0 ||
         (uint32_t)status.st_dev != mapping->dev ||
         (uint64_t)status.st_ino != mapping->inode);
    if (*count == *capacity) {
        size_t grown = *capacity == 0 ? 16 : 2 * *capacity;
        struct deleted_answer *bigger = realloc(*answers,
            grown * sizeof(**answers));
        if (bigger == 0) return deleted;
        *answers = bigger;
        *capacity = grown;
    }
    (*answers)[*count].name = mapping->name;
    (*answers)[*count].dev = mapping->dev;
    (*answers)[*count].inode = mapping->inode;
    (*answers)[*count].deleted = deleted;
    ++*count;
    return deleted;
}

static void emit_view(const struct view_snapshot *snapshot,
    uintptr_t start_stack, struct deleted_answer **answers, size_t *count,
    size_t *capacity,
    void (*visit)(const struct guest_mapping_view *, void *), void *context)
{
    const struct runtime_mapping *mapping = &snapshot->mapping;
    struct guest_mapping_view view;

    memset(&view, 0, sizeof(view));
    view.start = mapping->start;
    view.end = mapping->end;
    view.perms = mapping->perms;
    view.shared = (mapping->flags & MAPPING_SHARED) != 0;
    if ((mapping->flags & MAPPING_FILE) != 0) {
        view.offset = mapping->offset;
        view.dev = mapping->dev;
        view.inode = mapping->inode;
        if (snapshot->text != 0)
            snprintf(view.name, sizeof(view.name), "%s%s", snapshot->text,
                snapshot_deleted(snapshot, answers, count, capacity) ?
                " (deleted)" : "");
    } else if ((mapping->flags & MAPPING_SHARED_ANON) != 0) {
        /* Linux backs it with an unlinked shmem file named dev/zero; its
           dev and inode have no counterpart here and are 0. */
        view.offset = mapping->offset;
        strcpy(view.name, "/dev/zero (deleted)");
    } else if (minimum_break != 0 && mapping->start <= current_break &&
        mapping->end >= align_up(minimum_break, page_size)) {
        strcpy(view.name, "[heap]");
    } else if (start_stack != 0 && mapping->start <= start_stack &&
        mapping->end >= start_stack) {
        strcpy(view.name, "[stack]");
    }
    visit(&view, context);
}

/* Appends the merged view of *mapping to the snapshot array, with a copy
   of its name.  Caller holds runtime_mapping_lock.  0, or -1 (no memory). */
static int snapshot_add_locked(struct view_snapshot **views, size_t *count,
    size_t *capacity, const struct runtime_mapping *mapping)
{
    struct view_snapshot *entry;
    if (*count == *capacity) {
        size_t grown = *capacity == 0 ? 32 : 2 * *capacity;
        struct view_snapshot *bigger = realloc(*views,
            grown * sizeof(**views));
        if (bigger == 0) return -1;
        *views = bigger;
        *capacity = grown;
    }
    entry = &(*views)[(*count)++];
    entry->mapping = *mapping;
    entry->text = 0;
    if ((mapping->flags & MAPPING_FILE) != 0 && mapping->name >= 0) {
        const char *text = name_table[mapping->name].text;
        size_t guest_length = strlen(text);
        size_t size = guest_length + strlen(text + guest_length + 1) + 2;
        entry->text = malloc(size);
        if (entry->text == 0) {
            --*count;
            return -1;
        }
        memcpy(entry->text, text, size);
    }
    return 0;
}

int guest_memory_for_each_mapping(
    void (*visit)(const struct guest_mapping_view *, void *), void *context)
{
    int failed = 0;
    uintptr_t arg_start, arg_end, env_start, env_end, start_stack;
    size_t runtime_index = 0;
    size_t load_index = 0;
    struct runtime_mapping current;
    int have_current = 0;
    struct view_snapshot *views = 0;
    size_t view_count = 0, view_capacity = 0, i;
    struct deleted_answer *answers = 0;
    size_t answer_count = 0, answer_capacity = 0;

    guest_process_layout(&arg_start, &arg_end, &env_start, &env_end,
        &start_stack);
    pthread_mutex_lock(&runtime_mapping_lock);
    while (runtime_index < runtime_table.count ||
        load_index < load_table.count) {
        const struct runtime_mapping *next;
        if (load_index == load_table.count ||
            (runtime_index < runtime_table.count &&
             runtime_table.items[runtime_index].start <
                load_table.items[load_index].start))
            next = &runtime_table.items[runtime_index++];
        else next = &load_table.items[load_index++];
        if (next->start < GUEST_MIN_ADDRESS || next->end > GUEST_MAX_ADDRESS)
            continue;
        if (have_current && identity_mergeable(&current, next)) {
            current.end = next->end;
            continue;
        }
        if (have_current &&
            snapshot_add_locked(&views, &view_count, &view_capacity,
                &current) != 0) {
            have_current = 0;
            failed = 1;
            break;
        }
        current = *next;
        have_current = 1;
    }
    if (have_current && snapshot_add_locked(&views, &view_count,
            &view_capacity, &current) != 0)
        failed = 1;
    pthread_mutex_unlock(&runtime_mapping_lock);
    for (i = 0; i != view_count; ++i) {
        if (!failed)
            emit_view(&views[i], start_stack, &answers, &answer_count,
                &answer_capacity, visit, context);
        free(views[i].text);
    }
    free(views);
    free(answers);
    return failed ? -1 : 0;
}

int guest_brk_initialize(uintptr_t initial_break)
{
    if (initial_break < GUEST_MIN_ADDRESS || initial_break >= GUEST_MAX_ADDRESS) {
        errno = ENOEXEC;
        return -1;
    }
    current_break = initial_break;
    minimum_break = initial_break;
    break_mapping_end = align_up(initial_break, page_size);
    return 0;
}

uintptr_t guest_brk_set(uintptr_t requested)
{
    uintptr_t requested_mapping_end;
    void *mapping;

    if (requested == 0) return current_break;
    if (requested < minimum_break) return current_break;
    if (requested < current_break) {
        requested_mapping_end = align_up(requested, page_size);
        if (requested_mapping_end < break_mapping_end) {
            munmap((void *)requested_mapping_end,
                break_mapping_end - requested_mapping_end);
            guest_memory_runtime_unmap(requested_mapping_end,
                break_mapping_end - requested_mapping_end);
            break_mapping_end = requested_mapping_end;
        }
        current_break = requested;
        return current_break;
    }
    if (requested >= GUEST_MAX_ADDRESS ||
        requested > UINTPTR_MAX - (page_size - 1u)) return current_break;
    requested_mapping_end = align_up(requested, page_size);
    if (requested_mapping_end > break_mapping_end) {
        mapping = mmap((void *)break_mapping_end,
            requested_mapping_end - break_mapping_end,
            PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (mapping == MAP_FAILED) return current_break;
        if ((uintptr_t)mapping != break_mapping_end) {
            munmap(mapping, requested_mapping_end - break_mapping_end);
            return current_break;
        }
        if (guest_memory_runtime_map(break_mapping_end,
                requested_mapping_end - break_mapping_end, 0) != 0) {
            munmap(mapping, requested_mapping_end - break_mapping_end);
            return current_break;
        }
        break_mapping_end = requested_mapping_end;
    }
    current_break = requested;
    return current_break;
}

/* What Linux's ELF loader maps for the segment: the file pages
   [map_start, page end of p_filesz) from the file at p_offset rounded down
   to the page, then the rest of p_memsz as anonymous read-write memory
   (executable too for an executable segment), as vm_brk_flags maps bss. */
static void record_load_views(uintptr_t map_start, uintptr_t segment_start,
    uintptr_t map_end, const Elf32_Phdr *header,
    const struct guest_mapping_source *source)
{
    int protection = protection_from_flags(header->p_flags);
    uintptr_t file_end = map_start;
    struct runtime_mapping view;

    if (header->p_filesz != 0) {
        file_end = align_up(segment_start + header->p_filesz, page_size);
        if (file_end > map_end) file_end = map_end;
    }
    pthread_mutex_lock(&runtime_mapping_lock);
    if (file_end > map_start) {
        memset(&view, 0, sizeof(view));
        view.start = map_start;
        view.end = file_end;
        set_identity_locked(&view, protection, 0,
            (uint64_t)header->p_offset - (uint64_t)(segment_start - map_start),
            source, 0, 0);
        (void)table_replace_locked(&load_table, view.start, view.end, &view);
    }
    if (map_end > file_end) {
        memset(&view, 0, sizeof(view));
        view.start = file_end;
        view.end = map_end;
        set_identity_locked(&view,
            PROT_READ | PROT_WRITE | (protection & PROT_EXEC), 0, 0, 0, 0, 0);
        (void)table_replace_locked(&load_table, view.start, view.end, &view);
    }
    pthread_mutex_unlock(&runtime_mapping_lock);
}
