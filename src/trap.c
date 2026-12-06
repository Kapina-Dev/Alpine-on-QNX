#include "linuxemu.h"
#include "code_map.h"

#include <string.h>
#include <unistd.h>

#define ARM_LINUX_SVC_0 0xef000000u
#define THUMB_LINUX_SVC_0 0xdf00u
#define LINUX_KUSER_MEMORY_BARRIER 0xffff0fa0u
#define LINUX_KUSER_CMPXCHG 0xffff0fc0u
#define LINUX_KUSER_GET_TLS 0xffff0fe0u
#define LINUX_KUSER_VERSION_ADDRESS 0xffff0ffcu
#define LINUX_KUSER_VERSION 5u
#define ARM_KUSER_VERSION_LOAD 0xe51cc003u

static size_t append_hex32(char *buffer, size_t position, uint32_t value)
{
    static const char digits[] = "0123456789abcdef";
    int shift;
    for (shift = 28; shift >= 0; shift -= 4)
        buffer[position++] = digits[(value >> shift) & 15u];
    return position;
}

/* Whether ARM condition code cond (bits 31:28) passes for the NZCV flags
   in cpsr. 0xe (AL) passes; 0xf is not a condition and never reaches here. */
static int arm_condition_passed(uint32_t cond, uint32_t cpsr)
{
    int n = (cpsr >> 31) & 1u;
    int z = (cpsr >> 30) & 1u;
    int c = (cpsr >> 29) & 1u;
    int v = (cpsr >> 28) & 1u;
    int result;

    switch (cond >> 1) {
    case 0: result = z; break;                 /* eq / ne */
    case 1: result = c; break;                 /* cs / cc */
    case 2: result = n; break;                 /* mi / pl */
    case 3: result = v; break;                 /* vs / vc */
    case 4: result = c && !z; break;           /* hi / ls */
    case 5: result = n == v; break;            /* ge / lt */
    case 6: result = !z && n == v; break;      /* gt / le */
    default: return 1;                         /* al */
    }
    return (cond & 1u) != 0 ? !result : result;
}

static void fatal_signal(int sig, siginfo_t *info, uintptr_t pc)
{
    char message[96];
    const char prefix[] = "linuxemu: fatal signal=0x";
    const char middle[] = " pc=0x";
    const char suffix[] = " address=0x";
    size_t length = 0;
    size_t i;

    for (i = 0; i < sizeof(prefix) - 1; ++i) message[length++] = prefix[i];
    length = append_hex32(message, length, (uint32_t)sig);
    for (i = 0; i < sizeof(middle) - 1; ++i) message[length++] = middle[i];
    length = append_hex32(message, length, (uint32_t)pc);
    for (i = 0; i < sizeof(suffix) - 1; ++i) message[length++] = suffix[i];
    length = append_hex32(message, length, (uint32_t)(uintptr_t)info->si_addr);
    message[length++] = '\n';
    write(STDERR_FILENO, message, length);
    /* Robust lists (decision 4): the signal-context walk (try-locks). */
    linux_futex_robust_exit_all(1);
    linux_diag_flush_final();
    _exit(125);
}

static void trap_handler(int sig, siginfo_t *info, void *argument)
{
    ucontext_t *context = argument;
    uintptr_t pc = context->uc_mcontext.cpu.gpr[15];
    const struct arm_patch_site *site = arm_patch_lookup(pc);
    uint32_t original = site != 0 ? site->original : 0;
    uint32_t width = site != 0 ? site->width : 4u;
    int is_svc = site != 0 && (site->thumb ?
        original == THUMB_LINUX_SVC_0 : original == ARM_LINUX_SVC_0);

    if (sig == SIGILL && pc == (uintptr_t)linuxemu_signal_return_trampoline) {
        if (guest_signal_return(context, 0) == 0) {
            guest_signal_apply_frame_mask(info);
            return;
        }
        fatal_signal(sig, info, pc);
    }
    if (sig == SIGILL &&
        pc == (uintptr_t)linuxemu_rt_signal_return_trampoline) {
        if (guest_signal_return(context, 1) == 0) {
            guest_signal_apply_frame_mask(info);
            return;
        }
        fatal_signal(sig, info, pc);
    }

    if (sig == SIGSEGV) {
        if (pc == LINUX_KUSER_GET_TLS) {
            context->uc_mcontext.cpu.gpr[0] = runtime_guest_tls();
            context->uc_mcontext.cpu.gpr[15] = context->uc_mcontext.cpu.gpr[14];
            return;
        }
        if (pc == LINUX_KUSER_MEMORY_BARRIER) {
            __sync_synchronize();
            context->uc_mcontext.cpu.gpr[15] = context->uc_mcontext.cpu.gpr[14];
            return;
        }
        if (pc == LINUX_KUSER_CMPXCHG) {
            volatile uint32_t *address =
                (volatile uint32_t *)context->uc_mcontext.cpu.gpr[2];
            uint32_t old_value = context->uc_mcontext.cpu.gpr[0];
            context->uc_mcontext.cpu.gpr[0] =
                __sync_val_compare_and_swap(address, old_value,
                    context->uc_mcontext.cpu.gpr[1]) == old_value ? 0 :
                    (uint32_t)-1;
            context->uc_mcontext.cpu.gpr[15] = context->uc_mcontext.cpu.gpr[14];
            return;
        }
        if ((uintptr_t)info->si_addr == LINUX_KUSER_VERSION_ADDRESS &&
            guest_memory_is_executable(pc, 4) &&
            *(const uint32_t *)pc == ARM_KUSER_VERSION_LOAD) {
            context->uc_mcontext.cpu.gpr[12] = LINUX_KUSER_VERSION;
            context->uc_mcontext.cpu.gpr[15] = (uint32_t)(pc + 4u);
            return;
        }
        if (guest_memory_is_executable(pc, 4) &&
            guest_signal_deliver(context, 11, info) == 0) {
            guest_signal_apply_frame_mask(info);
            return;
        }
        fatal_signal(sig, info, pc);
    }
    if (sig != SIGILL) fatal_signal(sig, info, pc);
    if (site == 0) {
        if (guest_memory_is_executable(pc, 2) &&
            guest_signal_deliver(context, 4, info) == 0) {
            guest_signal_apply_frame_mask(info);
            return;
        }
        fatal_signal(sig, info, pc);
    }
    if (width == 4u && arm_is_tpidruro_read(original)) {
        unsigned destination = (original >> 12) & 15u;
        /* A Thumb site's original reads as condition AL (an IT block's
           condition is not checked here); an ARM site keeps its own. */
        if (site->thumb ||
            arm_condition_passed(original >> 28,
                context->uc_mcontext.cpu.spsr))
            context->uc_mcontext.cpu.gpr[destination] = runtime_guest_tls();
    } else if (is_svc) {
        uint32_t syscall_number = context->uc_mcontext.cpu.gpr[7];
        uint32_t original_r0 = context->uc_mcontext.cpu.gpr[0];
        if (context->uc_mcontext.cpu.gpr[7] == 119u) {
            if (guest_signal_return(context, 0) == 0) {
                guest_signal_apply_frame_mask(info);
                return;
            }
            fatal_signal(sig, info, pc);
        }
        if (context->uc_mcontext.cpu.gpr[7] == 173u) {
            if (guest_signal_return(context, 1) == 0) {
                guest_signal_apply_frame_mask(info);
                return;
            }
            fatal_signal(sig, info, pc);
        }
        guest_thread_syscall_enter();
        linux_syscall_dispatch(context);
        guest_thread_syscall_leave();
        /* rt_sigprocmask: the guest's mask must outlive this handler
           (QNX restores the mask saved in the handler's frame). */
        if (syscall_number == 175u)
            guest_signal_apply_frame_mask(info);
        context->uc_mcontext.cpu.gpr[15] = (uint32_t)(pc + width);
        /* A delivered handler runs with its sa_mask (and the signal)
           blocked on the host too, until its sigreturn. */
        if (guest_signal_deliver_pending(context, syscall_number,
                original_r0, width) == 1)
            guest_signal_apply_frame_mask(info);
        return;
    } else {
        fatal_signal(sig, info, pc);
    }
    context->uc_mcontext.cpu.gpr[15] = (uint32_t)(pc + width);
}

int install_guest_traps(void)
{
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_sigaction = trap_handler;
    action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGILL, &action, 0) != 0) return -1;
    return sigaction(SIGSEGV, &action, 0);
}
