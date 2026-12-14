#ifndef SVBOX_USERSPACE_EXEC_H
#define SVBOX_USERSPACE_EXEC_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Reserve the fixed virtual address windows required by libsvbox_loader.so
 * (0x3f00000000, 16 MiB) and libsvbox_payload.so (0x3f80000000, 32 MiB)
 * using PROT_NONE | MAP_FIXED_NOREPLACE before GPU/Vulkan/JS/thread allocators
 * run. Returns 0 if the windows are clean/reserved (safe for forked children),
 * or -1 if an un-unmappable kernel/device VMA ([vdso]/[shmm]/[kshare] or /dev/)
 * already occupies either window (exact colliding VMA written to conflictOut).
 */
int ReserveSvboxExecVaWindows(char* conflictOut, size_t conflictCap);
void FormatSvboxVaMapsDiag(char* out, size_t cap);

/**
 * Execute a static AArch64 ET_EXEC ELF binary completely in userspace without
 * calling execve(2). Intended for HarmonyOS sandboxed environments where HNP
 * is unavailable and file-backed execve(2) is denied (EACCES/EPERM), while
 * fork(2) and anonymous executable memory (ALLOW_WRITABLE_CODE_MEMORY)
 * are permitted.
 *
 * Must be called in a single-threaded forked child process.
 * On success this function never returns.
 * On failure (before unmapping parent VMAs), returns a negative errno or -1
 * with errno set, leaving the child intact to _exit(127).
 */
int UserspaceExecStaticElf(const char* elfPath, char* const argv[], char* const envp[]);

#ifdef __cplusplus
}
#endif

#endif // SVBOX_USERSPACE_EXEC_H
