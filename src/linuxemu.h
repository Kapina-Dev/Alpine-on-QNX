#ifndef LINUXEMU_H
#define LINUXEMU_H

#define _QNX_SOURCE 1
/* The core builds with a 32-bit off_t; guest-visible file offsets and sizes
   must go through the *64 interfaces (pread64, lseek64, fstat64, ...). */
#define _LARGEFILE64_SOURCE 1
#include <sys/elf.h>
#include <pthread.h>
#include <signal.h>
#include <semaphore.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <ucontext.h>

/* QNX thread names of Linuxemu's own helper threads start with this; the
   guest threads are named by their Linux comm. */
#define LINUXEMU_INTERNAL_THREAD_PREFIX "linuxemu-internal-"

#define ARRAY_COUNT(array) (sizeof(array) / sizeof((array)[0]))
#define MAX_LOAD_SEGMENTS 32
#define MAX_PATCHES 4096
#define GUEST_MIN_ADDRESS 0x00010000u
#define GUEST_MAX_ADDRESS 0x70000000u
#define GUEST_STACK_SIZE (1024u * 1024u)
#define MAIN_ET_DYN_BIAS 0x20000000u
#define INTERPRETER_BIAS 0x60000000u

struct guest_image {
    uintptr_t entry;
    uintptr_t start_entry;
    uintptr_t interpreter_base;
    uintptr_t program_headers;
    uint32_t program_header_size;
    uint32_t program_header_count;
    uintptr_t initial_brk;
    uintptr_t start_code, end_code;   /* the main object's, as Linux's */
};

struct elf_object {
    uintptr_t entry;
    uintptr_t load_bias;
    uintptr_t program_headers;
    uint32_t program_header_size;
    uint32_t program_header_count;
    uintptr_t data_end;
    uintptr_t code_start, code_end;   /* PF_X PT_LOAD range, 0 if none */
};

uintptr_t align_down(uintptr_t value, uintptr_t alignment);
uintptr_t align_up(uintptr_t value, uintptr_t alignment);
int read_exact_at(int fd, void *buffer, size_t length, off64_t offset);

/* The file behind a mapping, for /proc/self/maps: dev and inode from
   fstat (dev is the host st_dev, as linux_stat64_store stores it), and the
   guest path of host_path ("" when the fd has no path record or it lies
   outside the root).  host_path is kept for the "(deleted)" check. */
struct guest_mapping_source {
    uint32_t dev;
    uint64_t inode;
    char guest_path[PATH_MAX];
    char host_path[PATH_MAX];
};
/* Fills source from fd and its host path (0 when it has none).  0, or -1
   with errno when fstat fails. */
int guest_memory_source_from_fd(int fd, const char *host_path,
    struct guest_mapping_source *source);

/* One /proc/self/maps line. */
struct guest_mapping_view {
    uintptr_t start, end;
    unsigned perms;      /* r=4 w=2 x=1 */
    int shared;
    uint64_t offset;
    uint32_t dev;        /* host st_dev, as linux_stat64_store stores it */
    uint64_t inode;
    char name[PATH_MAX + 16];   /* "" for none; "(deleted)" appended */
};
/* Calls visit for each guest mapping in address order, merged as Linux
   merges them; holds runtime_mapping_lock throughout (visit must take no
   lock that is held around a registry call).  0, or -1 when memory ran out
   (visit was not called). */
int guest_memory_for_each_mapping(
    void (*visit)(const struct guest_mapping_view *, void *), void *context);

int guest_memory_initialize(long page_size);
int guest_memory_map_load_segment(int fd, const Elf32_Phdr *header,
    uintptr_t load_bias, off_t file_size,
    const struct guest_mapping_source *source);
int guest_memory_finalize(void);
int guest_memory_is_executable(uintptr_t address, size_t length);
size_t guest_memory_segment_count(void);
void guest_memory_rollback(size_t segment_count);
int guest_memory_range_owned(uintptr_t address, size_t length);
int guest_memory_runtime_owned(uintptr_t address, size_t length);
/* 1 when every byte of the range is guest memory mapped readable and
   writable (runtime or ELF-loaded), else 0; with try_only, -EBUSY when
   the registry lock is busy (signal context).  The robust-list walk
   checks each word before it touches it. */
int guest_memory_range_writable(uintptr_t address, size_t length,
    int try_only);
int guest_memory_runtime_map(uintptr_t address, size_t length, int executable);
/* Records anonymous private read-write memory (read-write-execute when
   executable) with the given kind bits. */
int guest_memory_runtime_map_kind(uintptr_t address, size_t length,
    int executable, int anonymous, int readwrite);
/* Records a guest mmap: the kind bits the runtime queries answer from,
   and its identity for /proc/self/maps: host protection (PROT_*), shared,
   and the file (source, 0 for anonymous memory) at offset. */
int guest_memory_runtime_map_identity(uintptr_t address, size_t length,
    int executable, int anonymous, int readwrite, int protection, int shared,
    uint64_t offset, const struct guest_mapping_source *source);
/* The main guest stack: kind bits all 0, listed as [stack]. */
int guest_memory_runtime_map_stack(uintptr_t address, size_t length);
/* executable and readwrite follow protection (PROT_*). */
int guest_memory_runtime_protect(uintptr_t address, size_t length,
    int protection);
/* mprotect of ELF-loaded memory: updates its /proc/self/maps view. */
void guest_memory_load_protect(uintptr_t address, size_t length,
    int protection);
int guest_memory_runtime_is_plain(uintptr_t address, size_t length);
/* 1 when the runtime mapping at address is private anonymous memory, 0 when
   it is file backed or untracked; *run_end is where that answer next
   changes, clipped to limit. */
int guest_memory_runtime_anonymous_at(uintptr_t address, uintptr_t limit,
    uintptr_t *run_end);
/* madvise's view of the runtime mapping at address: private anonymous
   (*protection set from its permissions), shared (MAP_SHARED file or
   anonymous), other tracked memory (file-backed private, the main stack),
   or untracked; *run_end is the end of that mapping (or of the untracked
   gap), clipped to limit. */
enum { GUEST_ADVICE_UNTRACKED, GUEST_ADVICE_PRIVATE_ANONYMOUS,
    GUEST_ADVICE_SHARED, GUEST_ADVICE_OTHER };
int guest_memory_runtime_advice_kind(uintptr_t address, uintptr_t limit,
    uintptr_t *run_end, int *protection);
void guest_memory_runtime_unmap(uintptr_t address, size_t length);
void guest_memory_after_fork(void);
/* The futex identity of the guest word at address (Linux's rules for a
   futex without FUTEX_PRIVATE_FLAG): 1 when it lies in a MAP_SHARED file
   or shared anonymous mapping (key set: the file's dev, inode and offset
   of the word, or the creating process and serial of the mapping), 0 when
   it is private memory (the per-process futex list), -EFAULT when no
   guest mapping holds it.  try_only: take the registry lock with a
   try-lock and return -EBUSY instead of waiting (signal context). */
struct guest_futex_key;
int guest_memory_futex_key(uintptr_t address,
    struct guest_futex_key *key, int try_only);
int guest_brk_initialize(uintptr_t initial_break);
uintptr_t guest_brk_set(uintptr_t requested);

/* A patched instruction. ARM sites are 4 bytes. Thumb sites are a 4-byte
   TPIDRURO read (original holds both halfwords, first in the high half, so
   it matches the ARM 0xee1d0f70 pattern) or a 2-byte svc #0. */
struct arm_patch_site {
    uintptr_t address;
    uint32_t original;
    uint8_t width;
    uint8_t thumb;
};

int arm_patch_range(uintptr_t start, size_t length);
/* Read-only: 1 and *first when a 4-byte-aligned word in the range is one
   arm_patch_range would rewrite (ARM svc #0 or TPIDRURO read), else 0. */
int arm_patch_candidate(uintptr_t start, size_t length, uintptr_t *first);
/* LINUXEMU_PATCH_ANONYMOUS=1: patch anonymous memory made executable. */
void linux_syscall_set_patch_anonymous(int enabled);
int arm_patch_thumb_range(uintptr_t start, size_t length);
struct mapping_symbol;
/* Mapping symbols ($a/$t/$d) of a file's .symtab at their link addresses
   (st_value), sorted, into *out; only those in executable SHT_PROGBITS
   sections. A file without any (stripped) that shows Thumb evidence is
   decoded into synthesized ones (src/code_map.c); otherwise 0 with
   *count = 0 (ARM). -1 when the table can't be read (allocation or I/O),
   or with ENOEXEC when stripped code can't be decoded safely (recorded as
   diagnostic detail=undecodable-code). The caller frees *out. */
int arm_mapping_symbols_load(int fd, const Elf32_Shdr *sections,
    size_t section_count, uint64_t file_size, struct mapping_symbol **out,
    size_t *count);
/* Patch [start, start + size) run by run: the code state at runtime address
   a is the symbols' state at a - bias. ARM runs get arm_patch_range, Thumb
   runs arm_patch_thumb_range, data runs nothing; no symbols means ARM. */
int arm_patch_code_runs(uintptr_t start, size_t size, uintptr_t bias,
    const struct mapping_symbol *symbols, size_t count);
int arm_patch_elf_mapping(int fd, off64_t offset, uintptr_t address,
    size_t length);
void arm_patch_forget_range(uintptr_t address, size_t length);
const struct arm_patch_site *arm_patch_lookup(uintptr_t address);
size_t arm_patch_count(void);
/* With LINUXEMU_VERBOSE: "linuxemu: patch-sites ino=<n> offset=0x<o>
   length=0x<l> sites=<n>" for one patched file mapping. */
void arm_patch_report(int fd, uint64_t offset, uint64_t length, size_t sites);
int arm_patch_any_in_range(uintptr_t start, size_t length);
void arm_patch_rollback(size_t patch_count);

int load_guest_image(const char *path, struct guest_image *image);

#define LINUXEMU_UTS_RELEASE "5.15.0-linuxemu"
#define LINUXEMU_UTS_VERSION "Linuxemu on BlackBerry 10/QNX"

int guest_path_initialize(const char *root);
int guest_path_resolve(const char *path, int allow_missing_leaf,
    char *host_path, size_t host_path_size);
int guest_path_resolve_nofollow(const char *path, char *host_path,
    size_t host_path_size);
int guest_path_resolve_at(const char *host_directory, const char *path,
    int allow_missing_leaf, int nofollow, char *host_path,
    size_t host_path_size);
/* Resolve like guest_path_resolve{,_nofollow,_at}; a path that reaches
   /proc or /sys yields root+guest path in host_path and *synthetic = 1
   instead of being walked further.  host_directory 0 = relative to cwd. */
int guest_path_lookup(const char *host_directory, const char *path,
    int allow_missing_leaf, int nofollow, char *host_path,
    size_t host_path_size, int *synthetic);
/* 1 and the guest path when host_path is root+/proc… or root+/sys…. */
int guest_path_synthetic(const char *host_path, char *guest, size_t size);
/* Refuses a procfs-unaware call on a synthetic host_path: -1 with errno
   EXDEV (either name of a rename, its parent existing), EADDRINUSE (an
   AF_UNIX bind, node exists), EEXIST (creating, node exists),
   ENOENT/ENOTDIR (node missing) or EACCES.  use says which call: USE and
   CREATE are also the values of allow_missing_leaf in the resolve forms. */
#define GUEST_PATH_REFUSE_USE 0
#define GUEST_PATH_REFUSE_CREATE 1
#define GUEST_PATH_REFUSE_BIND 2
#define GUEST_PATH_REFUSE_RENAME 3
int guest_path_refuse(const char *host_path, int use);
/* The resolve forms above refuse a path that reaches /proc or /sys through
   guest_path_refuse: only procfs-aware call sites use guest_path_lookup. */
int guest_path_getcwd(char *buffer, size_t size);
int guest_path_readlink(const char *path, char *buffer, size_t size);
int guest_path_chdir(const char *path);
int guest_path_fchdir(const char *host_path);
/* The guest path of a host file under the root (symlinks resolved), or of
   a host device the guest names (/dev/null; /dev/ttypN as /dev/pts/N), or
   -1 with ENOENT when it lies outside the root. */
int guest_path_from_host(const char *host_path, char *output, size_t size);
const char *guest_path_root(void);
/* The root directory's stat, taken by guest_path_initialize. */
const struct stat64 *guest_path_root_status(void);
const char *guest_path_cwd(void);

int guest_process_initialize(const char *emulator);
/* The guest pid (guest_pid.h) at start-up, before any thread exists:
   0, or -1 with errno. */
int guest_process_pid_initialize(void);
/* A QNX pid's start time (the identity the pid and futex tables tell a
   reused pid by), 0 when unknown; this process's own is cached.  Not with
   the fd table lock held or in a guest_fd transient window. */
uint64_t guest_process_identity(pid_t pid);
uint32_t guest_process_personality(uint32_t persona);
int guest_process_no_new_privs(void);
void guest_process_set_no_new_privs(void);
int guest_process_nice(void);
void guest_process_set_nice(int nice);
/* /proc/<pid>/oom_score_adj: per process, -1000..1000, default 0.  Kept
   across fork and, through LINUXEMU_GUEST_OOM_ADJ, across execve.  QNX has
   no OOM killer it could steer. */
int guest_process_oom_adj(void);
void guest_process_set_oom_adj(int adjust);
/* The guest addresses create_guest_stack recorded, as Linux's mm fields:
   the argv strings [arg_start, arg_end), the environment strings
   [env_start, env_end) right above them, and start_stack (the initial
   stack pointer, at argc).  All 0 before the stack is built. */
void guest_process_layout(uintptr_t *arg_start, uintptr_t *arg_end,
    uintptr_t *env_start, uintptr_t *env_end, uintptr_t *start_stack);
/* The main image's code range, as Linux's start_code/end_code: the lowest
   p_vaddr and highest p_vaddr + p_filesz of its PF_X PT_LOAD segments, plus
   the load bias.  0 and 0 before the image is loaded. */
void guest_process_code(uintptr_t *start_code, uintptr_t *end_code);
const char *guest_process_initial_name(const char *loaded_path);
void guest_process_record_executable(const char *loaded_path);
const char *guest_process_executable(void);
/* /proc/self/exe: the guest path of the loaded image, "" when unknown. */
const char *guest_process_image(void);
void linux_diag_flush(void);
void linux_diag_flush_final(void);
void linux_diag_runtime_initialize(void);
void guest_signal_diagnostics_initialize(void);
int guest_process_retry_load(char *const arguments[]);
int guest_process_exec(const char *host_executable, const char *guest_executable,
    char *const guest_argv[], char *const guest_envp[]);
int32_t guest_signal_action(int linux_signal, const void *guest_action,
    void *guest_old_action, size_t signal_set_size);
int32_t guest_signal_legacy_action(int linux_signal, const void *guest_action,
    void *guest_old_action);
int32_t guest_signal_mask(int how, const void *guest_set, void *guest_old_set,
    size_t signal_set_size);
int32_t guest_signal_suspend(const void *guest_set, size_t signal_set_size);
struct iovec;
int32_t linux_writev_compat(int descriptor, const struct iovec *vectors,
    int count);
int32_t linux_preadv(int fd, const struct iovec *iov, int32_t count,
    int64_t offset, uint32_t flags, int vectored_kind);
int32_t linux_pwritev(int fd, const struct iovec *iov, int32_t count,
    int64_t offset, uint32_t flags, int vectored_kind);
int32_t linux_sendfile64(int out_fd, int in_fd, int64_t *offset,
    uint32_t count);
int32_t linux_fallocate(int fd, uint32_t mode, int64_t offset,
    int64_t length);
struct stat64;
struct statvfs64;
int32_t linux_host_stat_at(int dirfd, const char *guest_path,
    uint32_t at_flags, struct stat64 *out);
/* A guest call created host_path (owner store, Phase 6 part 3): record
   the creator as its owner.  Nothing in host mode. */
void linux_owner_created(const char *host_path);
int32_t linux_chown_at(int dirfd, const char *path, uint32_t uid,
    uint32_t gid, uint32_t at_flags);
int32_t linux_mknod_at(int dirfd, const char *path, uint32_t mode,
    uint32_t dev);
int32_t linux_statx(int dirfd, const char *path, uint32_t flags,
    uint32_t mask, void *out);
int32_t linux_statfs64_store(const struct statvfs64 *st, size_t guest_size,
    void *out);
int32_t linux_statfs64(const char *path, size_t guest_size, void *out);
int32_t linux_report_unsupported(uint32_t number, int32_t linux_error,
    const char *detail, const uint32_t *args);
int32_t guest_signal_send(pid_t process, int linux_signal, uint32_t number,
    const uint32_t *args);
int32_t guest_signal_queue_thread(int32_t process, int32_t thread,
    int linux_signal, const void *guest_information, uint32_t number,
    const uint32_t *args);
int32_t guest_signal_send_thread(int32_t process, int32_t thread,
    int linux_signal, uint32_t number, const uint32_t *args);
int guest_signal_host_mask(const void *guest_set, size_t signal_set_size,
    sigset_t *host_set);
int guest_signal_deliver(ucontext_t *context, int linux_signal,
    const siginfo_t *host_info);
/* A vfork parent's wait was interrupted: the signal return restarts it. */
int linux_vfork_rewind(ucontext_t *context, uint32_t syscall_number,
    uint32_t original_r0, uint32_t instruction_width, int arm_now);
void linux_vfork_returned(ucontext_t *context);
int guest_signal_deliver_pending(ucontext_t *context, uint32_t syscall_number,
    uint32_t original_r0, uint32_t instruction_width);
int guest_signal_return(ucontext_t *context, int realtime);
int32_t guest_signal_altstack(ucontext_t *context, const void *guest_stack,
    void *guest_old_stack);
int guest_signal_from_host(int host_signal);
/* Checks once, at start-up, where QNX's signal frame keeps the mask that
   SignalReturn restores (guest_signal.c). */
void guest_signal_frame_probe(void);
/* Gives real-time signals at SIG_DFL the queueing default action (QNX
   queues a real-time signal only with SA_SIGINFO). */
void guest_signal_queue_defaults(void);
/* Makes the calling thread's guest mask the host mask the trap handler
   returns with (after rt_sigprocmask and sigreturn); trap_information is
   the trap handler's siginfo.  Does nothing if the probe failed. */
void guest_signal_apply_frame_mask(siginfo_t *trap_information);
/* rt_sigqueueinfo (178): 0 or a negative Linux errno. */
int32_t guest_signal_queue_process(pid_t process, int linux_signal,
    const void *guest_information, uint32_t number, const uint32_t *args);
/* Linux signals that have a guest handler (action above SIG_IGN). */
void guest_signal_handled_mask(uint32_t words[2]);
/* Linux signals whose action is SIG_IGN. */
void guest_signal_ignored_mask(uint32_t words[2]);
/* Linux signals whose delivery acts: a guest handler, or a default that
   ends or stops the process (not ignored ones). */
void guest_signal_acting_mask(uint32_t words[2]);
/* Takes and discards process-queue entries in unblocked whose action
   ignores them. */
void guest_signal_drop_ignored(const uint32_t unblocked[2]);
/* execve: writes LINUXEMU_GUEST_PENDING=... for the signals pending now
   (1), or nothing (0); the new image raises them again at start-up
   (process-directed for the process's, thread-directed for the calling
   thread's queue). */
int guest_signal_exec_pending(char *buffer, size_t size);
void guest_signal_restore_pending(const char *value);
/* Installs the handler of the host signal the collector pokes a guest
   thread with after routing it a signal (0 or -1). */
int guest_signal_poke_install(void);
/* signalfd's collector took host_signal: routes it to a guest thread that
   has it unblocked, or queues it in the process queue.  Returns the
   Linux signal queued for signalfd readers, or 0. */
int guest_signal_collected(int host_signal, const siginfo_t *information);
/* One 128-byte Linux struct signalfd_siginfo for a taken signal. */
void guest_signal_signalfd_record(unsigned char record[128], int linux_signal,
    const siginfo_t *information);
extern void linuxemu_signal_return_trampoline(void);
extern void linuxemu_rt_signal_return_trampoline(void);

int32_t linux_time_syscall(uint32_t number, uint32_t arguments[6]);
int32_t linux_poll_syscall(uint32_t number, uint32_t arguments[6]);
/* Linux poll bits (also the low epoll bits) to host poll bits and back. */
short linux_poll_events_to_host(short value);
short linux_poll_events_to_linux(short value);
/* A guest timespec (NULL: -1, wait forever) to milliseconds, nanoseconds
   rounded up; 0 or -EINVAL. */
int linux_poll_timespec_timeout(const void *address, int time64,
    int *milliseconds);
/* Fills entry for guest fd (not hidden) watching host events: the native
   poll target, minus the write bits a typed fd's ready_now decides.
   Returns the host bits ready_now reports ready now (0 when none). */
struct pollfd;
short linux_poll_target_entry(int fd, short events, struct pollfd *entry);
/* Host revents of an untyped fd, with POLLHUP added (and POLLIN taken out)
   for a pipe read end at EOF, which QNX reports only as readable.  status
   is the fd's fstat64, or 0 to take it when needed. */
short linux_poll_pipe_hangup(int fd, short revents,
    const struct stat64 *status);
/* The signal protocol of every poll, select and epoll wait: begin opens
   the thread's signal-wait fd (signal_wait_fd, to poll beside the guest's
   fds) and, for ppoll/pselect6/epoll_pwait with a mask (guest_set not 0),
   swaps in the guest's mask; end restores the mask, as after an
   interrupted wait when interrupted is set.  Without a mask the fd is
   still needed: a signal that arrives after the syscall started but
   before the host wait blocks interrupts nothing, and only the byte its
   handler posts ends the wait.  begin returns 0 or a negative Linux
   errno; end does nothing when begin was not called or failed. */
struct linux_poll_mask {
    sigset_t old;
    uint32_t old_words[2];
    int signal_wait_fd;
    int masked;
};
int32_t linux_poll_mask_begin(const void *guest_set, uint32_t size,
    struct linux_poll_mask *mask);
void linux_poll_mask_end(struct linux_poll_mask *mask, int interrupted);
int32_t linux_resource_syscall(uint32_t number, uint32_t args[6]);
int linux_resource_memory(uint64_t *total, uint64_t *free_bytes);
void linux_resource_note_exec(const uint32_t args[6]);
void linux_resource_after_fork(void);
/* The calling thread's CPU affinity as sched_getaffinity gives it: fills
   up to capacity 32-bit words and returns how many describe the CPUs, or 0
   when QNX gives no answer. */
unsigned linux_resource_cpus_allowed(uint32_t *words, unsigned capacity);
int32_t linux_ioctl(int fd, uint32_t request, void *guest_argument);
int32_t linux_socket_syscall(uint32_t number, uint32_t arguments[6]);
/* 1 when fd is a host AF_UNIX socket, the only kind that gets async I/O
   (FIOASYNC, O_ASYNC, F_SETOWN); else 0.  errno untouched (linux_socket.c). */
int linux_socket_async_capable(int fd);
int32_t linux_futex(uint32_t *address, uint32_t operation, uint32_t value,
    const void *guest_timeout, uint32_t *second_address, uint32_t bitset);
int32_t linux_futex_wake(uint32_t *address, int count, uint32_t bitset);
/* A wake without FUTEX_PRIVATE_FLAG, routed by the memory the word is in
   (thread exit's clear_child_tid, robust lists): the number woken.
   from_signal: from a signal handler, so no blocking lock (a busy mapping
   registry skips the wake) and no wake of a private word (the process is
   dying, its own waiters with it). */
int32_t linux_futex_wake_routed(uint32_t *address, int count,
    int from_signal);
void linux_futex_after_fork(void);
/* set_robust_list (338): records head for the calling thread; length
   must be 12 (-EINVAL).  get_robust_list (339): tid 0 is the caller; a
   thread of this process gives its head and 12; another process's
   thread -EPERM; an unknown tid -ESRCH. */
int32_t linux_set_robust_list(uint32_t head, uint32_t length);
int32_t linux_get_robust_list(int32_t tid, uint32_t *head_out,
    uint32_t *length_out);
/* Linux's exit_robust_list for one thread's list (guest_tid owns the
   words): each word whose tid bits are guest_tid becomes OWNER_DIED
   (WAITERS kept) and, with WAITERS, gets a routed wake of 1.  An
   unreadable entry ends the walk silently.  from_signal: no blocking
   lock (busy checks end the walk, wakes are skipped as in
   linux_futex_wake_routed). */
void linux_futex_robust_exit(uint32_t head, int32_t guest_tid,
    int from_signal);
/* The walk for every guest thread of this process (exit_group, execve,
   fatal signals).  Run once at a time: a walk that faults re-enters
   through the trap handler's fatal path, which then skips it. */
void linux_futex_robust_exit_all(int from_signal);

int guest_thread_initialize(void);
int32_t guest_thread_clone(ucontext_t *context);
int32_t guest_thread_tid(void);
/* The main thread's guest tid: the guest pid. */
int32_t guest_thread_main_tid(void);
/* 1 when tid is one of this process's live guest threads. */
int guest_thread_exists(int32_t tid);
/* 1 when a guest thread other than the caller is live. */
int guest_thread_others(void);
/* Calls visit for each live guest thread, oldest first, with a copy of its
   tid, name (15 characters at most) and host thread.  The registry lock is
   held only while copying, so visit may take any lock.  A thread that
   starts or ends meanwhile may be missed or still shown. */
void guest_thread_for_each(void (*visit)(int32_t tid, const char *name,
    pthread_t host, void *context), void *context);
void guest_thread_name_set(const char *name);
void guest_thread_name_get(char name[16]);
/* Sets the name of guest thread tid (a /proc/<pid>/task/<tid>/comm
   write): 0, or -1 when no such thread exists. */
int guest_thread_name_set_tid(int32_t tid, const char *name);
/* Guest thread tid's pending signals (its own queue) and blocked mask:
   0, or -1 when no such thread exists. */
int guest_thread_signal_words(int32_t tid, uint32_t pending[2],
    uint32_t blocked[2]);
int32_t guest_thread_set_tid_address(uint32_t *address);
/* The calling thread's robust list (set_robust_list), and another's by
   tid (0 the caller): 0, or -ESRCH for a tid not of this process. */
void guest_thread_robust_set(uint32_t head, uint32_t length);
int guest_thread_robust_get(int32_t tid, uint32_t *head, uint32_t *length);
/* visit(head, tid) for every guest thread with a list.  from_signal: the
   registry is taken with a try-lock; if it is busy only the calling
   thread is visited. */
void guest_thread_robust_for_each(
    void (*visit)(uint32_t head, int32_t tid, int from_signal),
    int from_signal);
int guest_thread_defer_active_stack_unmap(uintptr_t address, size_t length);
void guest_thread_after_fork(void);
/* Resets the visible-pid cache in a fork child (called from
   guest_thread_after_fork). */
void linux_procfs_process_after_fork(void);
void guest_thread_exit(int status) __attribute__((noreturn));
void guest_thread_signal_pending(int linux_signal, const siginfo_t *information);
int guest_thread_take_pending(siginfo_t *information, int *has_information);
/* The calling thread's queue: takes the next signal in mask (lowest
   standard first, then real-time in order), or 0; and the signals it
   holds. */
int guest_thread_take_pending_mask(const uint32_t mask[2],
    siginfo_t *information);
void guest_thread_pending_mask(uint32_t words[2]);
/* Wakes the calling thread's futex and signal-wait waits. */
void guest_thread_signal_wake(void);
/* See guest_thread.c: hands a collected signal to a guest thread that has
   it unblocked (1), or 0 when every guest thread blocks it. */
int guest_thread_route_signal(int linux_signal, const siginfo_t *information,
    int resend_host_signal, int poke_host_signal);
/* The process-wide pending queue (guest_thread.c), fed by signalfd's
   collector.  queue: standard signals coalesce, real-time ones queue in
   order.  take_pending: the next signal in mask for normal delivery
   (routed entries included), or 0.  take_visible: the same for a signalfd
   read (routed entries skipped); *freed set when a full real-time ring
   got room (call linux_signalfd_collector_update once done).
   pending_mask: the signals queued (routed ones only with
   include_routed); full_mask: the real-time signals whose ring is full
   (the collector doesn't take them). */
void guest_process_signal_queue(int linux_signal, const siginfo_t *info);
int guest_process_take_pending(const uint32_t mask[2], siginfo_t *info);
int guest_process_take_visible(const uint32_t mask[2], siginfo_t *info,
    int *freed);
void guest_process_pending_mask(uint32_t words[2], int include_routed);
void guest_process_full_mask(uint32_t words[2]);
int32_t guest_thread_kill(int32_t tid, int host_signal);
void guest_thread_signal_mask_get(uint32_t words[2]);
void guest_thread_signal_mask_set(const uint32_t words[2]);
void guest_thread_signal_suspend_restore(const uint32_t words[2]);
void guest_thread_signal_delivery_mask(uint32_t words[2]);
void guest_thread_signal_suspend_cancel(void);
int guest_thread_signal_wait_begin(void);
void guest_thread_signal_wait_arm(void);
/* A queued signal the thread's current mask lets in and that acts. */
int guest_thread_signal_ready(void);
void guest_thread_poke_unblocked(int linux_signal, int poke_host_signal);
void guest_thread_signal_wait_interrupted(const uint32_t old_words[2]);
void guest_thread_signal_wait_complete(const uint32_t old_words[2]);
void guest_thread_signal_wait_end(void);
void guest_thread_syscall_enter(void);
void guest_thread_syscall_leave(void);
int guest_thread_syscall_active(void);
void guest_thread_futex_wait_begin(sem_t *semaphore);
int guest_thread_futex_wait_end(void);
void guest_thread_altstack_get(uint32_t *pointer, uint32_t *size);
void guest_thread_altstack_set(uint32_t pointer, uint32_t size);

int linux_errno_number(int host_errno);
int linux_open_flags(uint32_t linux_flags, int *host_flags);
uint32_t linux_status_flags(int host_flags);
void linux_stat64_store(void *guest_buffer,
    const struct stat64 *host_status);
void linux_rusage_store(void *guest_buffer, const struct rusage *host_usage);

void runtime_initialize(long page_size, int trace_enabled);
long runtime_page_size(void);
int runtime_trace_enabled(void);
uint32_t runtime_guest_tls(void);
void runtime_set_guest_tls(uint32_t value);
uintptr_t create_guest_stack(int guest_argc, char **guest_argv,
    const struct guest_image *image);
void linuxemu_enter_guest(uintptr_t entry, uintptr_t stack_pointer);

void linux_syscall_dispatch(ucontext_t *context);
/* Registers the exec-restore functions of the fd types linux_syscall.c
   owns.  Call before guest_fd_restore_records. */
void linux_syscall_register_fd_types(void);
/* eventfd (351) and eventfd2 (356): the guest fd or a negative Linux
   errno.  eventfd passes linux_flags 0. */
int32_t linux_eventfd_create(uint32_t initial, uint32_t linux_flags);
/* Registers the eventfd exec restore (called by
   linux_syscall_register_fd_types). */
void linux_eventfd_register(void);
/* eventfd's lock-free counter and readiness channel, shared by the other
   counter-backed objects (timerfd, signalfd).  The state lives at the
   start of one unnamed shm page; the guest's fd is a pipe read end that
   holds a byte while the counter is non-zero.  write_fd is the hidden
   channel write end, read_fd the guest's fd (drained by a settle). */
#define EVENTFD_PAGE 4096
struct eventfd_shared {
    uint64_t counter;
    uint32_t channel_full;
    uint32_t nonblock;
    uint32_t semaphore;
};
/* Adds value (raising the channel on 0 -> non-zero); 0 when the counter
   would pass 0xfffffffffffffffe. */
int eventfd_counter_add(struct eventfd_shared *shared, int write_fd,
    uint64_t value);
/* Takes the whole counter (1 in semaphore mode) and settles the channel
   when it reaches 0; returns 0 when empty. */
uint64_t eventfd_counter_take(struct eventfd_shared *shared, int write_fd,
    int read_fd);
/* Replaces the counter, then raises (non-zero) or settles (zero). */
void eventfd_counter_set(struct eventfd_shared *shared, int write_fd,
    int read_fd, uint64_t value);
uint64_t eventfd_counter_load(struct eventfd_shared *shared);
void eventfd_channel_raise(struct eventfd_shared *shared, int write_fd);
/* Drain, clear channel_full, re-check the counter (and re-raise). */
void eventfd_channel_settle(struct eventfd_shared *shared, int write_fd,
    int read_fd);
/* The 64-bit atomics behind the counter (ldrexd/strexd), for other
   8-byte aligned fields of a shared page.  cas64 returns the value seen;
   the swap happened when it equals expected. */
uint64_t eventfd_atomic_load64(volatile uint64_t *pointer);
uint64_t eventfd_atomic_cas64(volatile uint64_t *pointer, uint64_t expected,
    uint64_t desired);
/* The interruptible blocking wait of an eventfd read: sleeps until the
   channel (read_fd) may hold a byte, the counter is already non-zero, or
   timeout ms pass (0 back: re-check), or a guest signal arrives (-EINTR
   in Linux numbering, restarted by the trap's SA_RESTART path).  Holds
   nothing while it sleeps. */
int32_t eventfd_wait_readable(struct eventfd_shared *shared, int read_fd,
    int timeout);
/* After a wait: fd still carries object (another thread may have closed
   or replaced the number).  A blocked read returns EBADF when not. */
/* Maps a shared page (EVENTFD_PAGE bytes) from its shm fd, or 0. */
void *eventfd_map_page(int shm_fd);
/* A hidden copy of an fd that arrived over SCM_RIGHTS, or -1 (EMFILE when
   no hidden number is free). */
int eventfd_hidden_copy(int fd);
struct guest_fd_object;
int eventfd_still_attached(struct guest_fd_object *object, int fd);
/* A new channel: fds[0] the guest's pipe read end (admitted, nonblocking,
   FD_CLOEXEC when cloexec), fds[1] the hidden nonblocking write end,
   fds[2] a hidden zeroed shm page of EVENTFD_PAGE bytes mapped at *page.
   0, or -1 with errno and nothing left open. */
int eventfd_channel_open(const char *shm_prefix, int cloexec, int fds[3],
    void **page);
/* timerfd (linux_timerfd.c): timerfd_create (350), timerfd_settime (353,
   time64 411) and timerfd_gettime (354, time64 410).  time64 selects the
   guest itimerspec layout (two 16-byte timespecs instead of two 8-byte
   ones).  Each returns 0, the guest fd, or a negative Linux errno. */
int32_t linux_timerfd_create(int32_t clock, uint32_t flags);
int32_t linux_timerfd_settime(int fd, uint32_t flags, const void *new_spec,
    void *old_spec, int time64);
int32_t linux_timerfd_gettime(int fd, void *spec, int time64);
/* TFD_IOC_SET_TICKS (0x40085400): 0, or -ENOTTY when fd is no timerfd. */
#define LINUX_TFD_IOC_SET_TICKS 0x40085400u
int32_t linux_timerfd_set_ticks(int fd, const void *guest_ticks);
void linux_timerfd_after_fork(void);
/* Registers the timerfd exec-record restore and SCM_RIGHTS receive. */
void linux_timerfd_register(void);
/* signalfd (linux_signalfd.c): signalfd (349, flags 0) and signalfd4
   (355).  fd -1 creates; an existing signalfd gets the new mask.  The
   guest fd or a negative Linux errno. */
int32_t linux_signalfd(int fd, const void *mask, uint32_t size,
    uint32_t flags);
/* Recomputes the union of the live signalfds' masks and wakes the
   collector to wait on it (cheap; does nothing before the collector
   exists).  Async-signal-safe. */
void linux_signalfd_collector_update(void);
void linux_signalfd_after_fork(void);
/* Registers the signalfd exec-record restore and SCM_RIGHTS receive. */
void linux_signalfd_register(void);
/* inotify (linux_inotify.c) on QNX's native inotify: inotify_init (316,
   flags 0) and inotify_init1 (360), inotify_add_watch (317),
   inotify_rm_watch (318).  The guest fd, a watch descriptor or 0, or a
   negative Linux errno. */
int32_t linux_inotify_init(uint32_t linux_flags);
int32_t linux_inotify_add_watch(int fd, const char *guest_path,
    uint32_t mask);
int32_t linux_inotify_rm_watch(int fd, int32_t wd);
/* 1 when fd is a native inotify fd (fstat64 matches /dev/fsnotify's
   st_dev/st_ino, recorded at registration), else 0. */
int linux_inotify_is_native(int fd);
/* Attaches a fresh inotify object to fd: 0, or -1 with errno. */
int linux_inotify_attach(int fd);
/* readv on an inotify fd (native readv; an empty nonblocking queue is
   -EAGAIN): 1 with *result set, or 0 when fd is no inotify fd. */
int linux_inotify_readv(int fd, const struct iovec *vectors, int count,
    int32_t *result);
/* Records /dev/fsnotify's identity. */
void linux_inotify_register(void);
/* epoll_create (250) passes 0 after checking size > 0; epoll_create1
   (357) passes its flags.  The guest fd or a negative Linux errno. */
int32_t linux_epoll_create(uint32_t linux_flags);
/* Serialises a number's registration with close, dup2 and dup3 on it. */
void linux_fd_replace_lock(void);
void linux_fd_replace_unlock(void);
void linux_epoll_after_fork(void);
int32_t linux_epoll_ctl(int epfd, int op, int fd, const void *event);
/* epoll_wait (252), epoll_pwait (346) and epoll_pwait2 (441, timespec
   converted by the caller); sigmask 0 means none. */
int32_t linux_epoll_wait(int epfd, void *events, int maxevents,
    int timeout_ms, const void *sigmask, uint32_t sigsetsize);
/* mmap-backed zeroed storage for interest lists and poll arrays (no
   malloc in the syscall handler); 0 on failure. */
void *epoll_storage_alloc(size_t size);
void epoll_storage_free(void *memory, size_t size);
/* Registers the epoll exec restore (linux_syscall_register_fd_types);
   restore_finish runs after guest_fd_restore_records. */
void linux_epoll_register(void);
void linux_epoll_restore_finish(void);
/* Nested epoll and epoll in poll/select (linux_epoll.c).  acquire: the
   referenced epoll object on a guest fd, or 0.  expand appends the host
   pollfds of ep's enabled items, recursively (nested epolls' items follow
   the instance's own entries); returns the count, or -1 with ELOOP past
   depth 5 or ENOMEM past capacity.  expanded_ready: 1 when an expanded
   item is ready after the caller's poll() (ready_now and identity checked),
   consuming no EPOLLET or EPOLLONESHOT state.  A probe brackets the poll:
   begin returns a channel to poll beside the expanded fds (-1 if none),
   which any epoll list change makes readable; end returns 1 when a list
   changed since begin (expand again before waiting longer). */
struct guest_fd_object;
struct guest_fd_object *linux_epoll_acquire(int fd);
int linux_epoll_expand(struct guest_fd_object *ep, struct pollfd *out,
    int capacity, int depth);
int linux_epoll_expanded_ready(struct guest_fd_object *ep,
    const struct pollfd *in, int count);
int linux_epoll_probe_begin(unsigned *generation);
int linux_epoll_probe_end(unsigned generation, int woke);
int install_guest_traps(void);

#endif
