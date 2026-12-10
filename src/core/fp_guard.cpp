// The runtime sets FZ+DAZ in MXCSR but leaves the exception mask bits clear, so an inexact, overflow or underflow result faults on the host; the handler masks them in the live MXCSR and resumes.

#include "core/fp_guard.h"

#ifdef _WIN32
#include <Windows.h>
#else
#include <csignal>
#include <ucontext.h>
#endif
#if defined(__x86_64__) || defined(_M_X64)
#include <xmmintrin.h>
#elif defined(__aarch64__) && defined(__linux__)
#include <asm/sigcontext.h>
#include <cstddef>
#endif

std::atomic<uint64_t> g_kameo_fp_exception_count{0};
std::atomic<uint32_t> g_kameo_fp_last_code{0};
std::atomic<uint32_t> g_kameo_fp_last_mxcsr{0};
std::atomic<uint64_t> g_kameo_fp_last_rip{0};

namespace {

#ifdef _WIN32
LONG WINAPI GuestFpExceptionHandler(EXCEPTION_POINTERS* ep) {
    switch (ep->ExceptionRecord->ExceptionCode) {
        case 0xC000008C:  // STATUS_FLOAT_DIVIDE_BY_ZERO
        case 0xC000008D:  // STATUS_FLOAT_OVERFLOW
        case 0xC000008E:  // STATUS_FLOAT_UNDERFLOW
        case 0xC000008F:  // STATUS_FLOAT_INEXACT_RESULT
        case 0xC0000090:  // STATUS_FLOAT_INVALID_OPERATION
        case 0xC0000091:  // STATUS_FLOAT_STACK_CHECK
            g_kameo_fp_exception_count.fetch_add(1, std::memory_order_relaxed);
            g_kameo_fp_last_code.store(ep->ExceptionRecord->ExceptionCode,
                                       std::memory_order_release);
            g_kameo_fp_last_mxcsr.store(ep->ContextRecord->MxCsr,
                                        std::memory_order_release);
            g_kameo_fp_last_rip.store(
                reinterpret_cast<uint64_t>(ep->ExceptionRecord->ExceptionAddress),
                std::memory_order_release);
            ep->ContextRecord->MxCsr |= _MM_MASK_MASK;
            return EXCEPTION_CONTINUE_EXECUTION;
        default:
            return EXCEPTION_CONTINUE_SEARCH;
    }
}
#else
void GuestFpExceptionHandler(int /*sig*/, siginfo_t* si, void* ctx) {
    switch (si->si_code) {
        case FPE_FLTDIV:
        case FPE_FLTOVF:
        case FPE_FLTUND:
        case FPE_FLTRES:
        case FPE_FLTINV:
        case FPE_FLTSUB: {
            auto* uc = static_cast<ucontext_t*>(ctx);
#if defined(__x86_64__)
            const uint32_t mxcsr = uc->uc_mcontext.fpregs->mxcsr;
            g_kameo_fp_exception_count.fetch_add(1, std::memory_order_relaxed);
            g_kameo_fp_last_code.store(static_cast<uint32_t>(si->si_code),
                                       std::memory_order_release);
            g_kameo_fp_last_mxcsr.store(mxcsr, std::memory_order_release);
            g_kameo_fp_last_rip.store(
                static_cast<uint64_t>(uc->uc_mcontext.gregs[REG_RIP]),
                std::memory_order_release);
            // The status bits (0-5) are cleared too, or the next FP op faults again at once.
            uc->uc_mcontext.fpregs->mxcsr = (mxcsr & ~0x003Fu) | _MM_MASK_MASK;
#elif defined(__aarch64__) && defined(__linux__)
            // The kernel restores FPCR and FPSR from the FPSIMD record in the signal frame. Clear the trap
            // enables there (IOE, DZE, OFE, UFE, IXE, IDE) and the cumulative flags; keep the rounding and
            // flush-to-zero modes the runtime set.
            constexpr uint32_t kFpcrTrapEnables = 0x9F00u;
            constexpr uint32_t kFpsrExceptionFlags = 0x9Fu;
            auto& records = uc->uc_mcontext.__reserved;
            for (size_t i = 0; i + sizeof(_aarch64_ctx) <= sizeof(records);) {
                const auto* header = reinterpret_cast<const _aarch64_ctx*>(records + i);
                if (header->magic == 0 || header->size < sizeof(*header) || header->size % 16 != 0 ||
                    header->size > sizeof(records) - i) break;
                if (header->magic == FPSIMD_MAGIC && header->size == sizeof(fpsimd_context)) {
                    auto* fp = reinterpret_cast<fpsimd_context*>(records + i);
                    g_kameo_fp_exception_count.fetch_add(1, std::memory_order_relaxed);
                    g_kameo_fp_last_code.store(static_cast<uint32_t>(si->si_code),
                                               std::memory_order_release);
                    g_kameo_fp_last_mxcsr.store(fp->fpcr, std::memory_order_release);  // FPCR here
                    g_kameo_fp_last_rip.store(uc->uc_mcontext.pc, std::memory_order_release);
                    fp->fpcr &= ~kFpcrTrapEnables;
                    fp->fpsr &= ~kFpsrExceptionFlags;
                    break;
                }
                i += header->size;
            }
#endif
            break;
        }
        default:
            break;
    }
}
#endif

}  // namespace

#ifdef _WIN32
void* InstallGuestFpExceptionHandlerWin() {
    return AddVectoredExceptionHandler(1, GuestFpExceptionHandler);
}
#else
void* InstallGuestFpExceptionHandlerPosix() {
    struct sigaction sa{};
    sa.sa_sigaction = GuestFpExceptionHandler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    auto* old_sa = new struct sigaction{};
    sigaction(SIGFPE, &sa, old_sa);
    return old_sa;
}
#endif

void RemoveGuestFpExceptionHandler(void* handle) {
    if (!handle) return;
#ifdef _WIN32
    RemoveVectoredExceptionHandler(handle);
#else
    auto* old_sa = static_cast<struct sigaction*>(handle);
    sigaction(SIGFPE, old_sa, nullptr);
    delete old_sa;
#endif
}
