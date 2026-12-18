/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * Origin: rb-k33 b4-tree 6a36d992 iokit/Kernel/hakios.gpu.cpp (the 8796 daily line, 1b2dae9: the service the daily
 * 16.5's HakiosMetal opens). Ported to xnu-12377 (A-K8): the msm interface as it was (selectors, structures, error
 * codes); started by bsd/dev/vayu_adreno.c only when the Adreno 640 is kept (gpu=1 vayu_gpu=1, vayu27=1), so QEMU and
 * a run without them never see the service; the calls it makes are sys/vayu_gpu.h's.
 *
 * A-K8b, the GPU contract with SweetSurface and SweetFramebuffer (both on this branch):
 *  - 0x7e: a SweetSurface's pixels as a buffer (its own memory descriptor: a kernel buffer, or one contiguous run
 *    below 4 GB with vayu_surface_contig=1 -- what fb_zero's MDP scans out). The surface is held while the buffer is.
 *    A client's own memory with a surface around it (prepared, or a snapshot) is refused: kIOReturnUnsupported;
 *  - every submission that names a surface cleans it to memory first (CPU -> GPU, no seed shortcut) and stores its
 *    fence in the surface (gpuFence, release); the display waits for that fence before it flips or copies the surface
 *    and, for a copy, invalidates it for the CPU (fence-to-present, SweetFramebuffer.cpp);
 *  - 0x7f: the caller's pixels copied to the panel (sweet_fb_vayu_show);
 *  - every request's structure length is checked against its own (the oldest libdrm form .. the current one), not
 *    against the union; a buffer made, or given again, is cleaned and invalidated before the client sees it;
 *  - HakiosGPUFillSurface() for vayu_gpufb_test=1: the GPU writes a gradient into a surface (CP_MEM_WRITE rows).
 *
 * HakiosGPU: the phone's Adreno for programs to draw with.
 *
 * bsd/dev/hakios.adreno.c wakes the GPU and, with boot-arg adreno_keep=1, keeps it on and
 * starts this service. A program that opens it speaks the interface of Linux's msm DRM driver,
 * the one Mesa's freedreno knows: every request of that interface is a call of the user client
 * with the request's number as the selector and the request's structure passed in and back
 * (userland: tools/mesa/hakios-drm, which stands in for libdrm inside Mesa). What Linux does
 * with mmap() on the device is the client memory of the type that is the buffer's handle.
 *
 * What there is of the interface is what freedreno uses to draw: parameters, buffers (made,
 * told their address in the GPU's address space, mapped, given back), submission of command
 * buffers, and waiting for one to be done. A buffer is wired kernel memory entered into the 3D
 * core's SMMU context; it is zero when made, and write-combined: what the program writes goes to
 * memory, where the GPU reads it, and not into this processor's cache (as Linux maps them for
 * freedreno; boot-arg gpu_cached=1 makes them ordinary memory, pushed out of the cache whenever
 * the GPU is given something to do: see submit()).
 *
 * One request is not Linux's: a buffer that is the memory of an IOSurface (surfaceBuffer()), for
 * drawing into what the display shows and for reading pictures where other programs have drawn
 * them. Linux hands such memory around as file descriptors; here it has a name already. That
 * memory is ordinary, cached memory, which everybody else reads and writes as such.
 *
 * Waiting for the core is asking again five times a millisecond; with vayu_gpu_irq=1 it is the
 * core's own interrupt that ends the sleep (vayu_gpu_wait_tick, bsd/dev/vayu_adreno.c).
 *
 * metal=N publishes the IOAcceleratorES that names the Metal bundle (HakiosAcceleratorStart()); with vayu_gles=1 it
 * also names iOS's own OpenGL ES renderer, AppleMetalGLRenderer (OpenGL ES 1/2/3 on Metal), for the programs that ask
 * for an EAGLContext themselves: an app. The window server brings its own OpenGL ES (libhakios.gl.dylib, built on Mesa),
 * so nothing there changes.
 *
 * Not here yet: more than one program's worth of care (every client's buffers are in the one
 * address space; a client that goes takes its own away), fences and buffers as file descriptors,
 * and recovery of a GPU that has stopped answering -- vayu_gpu_watchdog=1 restarts it, without that
 * it is reported and stays stopped (hakios_gpu_report()).
 */

#include <IOKit/IOLib.h>
#include <stddef.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <IOKit/IOKitServer.h>
#include <IOKit/system.h>
#include <kern/clock.h>
#include <kern/ipc_mig.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <mach/vm_param.h>
#include <sys/systm.h>
#include <os/atomic_private.h>

extern "C" {
/* bsd/dev/vayu_gpu_abi.c and vayu_adreno.c (bsd/sys/vayu_gpu.h, bsd/sys/vayu_locks.h: not seen from iokit) */
bool hakios_gpu_ready(void);
bool hakios_gpu_parameter(uint32_t which, uint64_t * value);
uint64_t hakios_gpu_address(uint64_t size);
void hakios_gpu_address_free(uint64_t address, uint64_t size);
bool hakios_gpu_map(uint64_t address, uint64_t phys, bool read_only);
void hakios_gpu_mapped(void);
void hakios_gpu_unmap(uint64_t address, uint64_t size);
void hakios_gpu_to_memory(void * start, uint64_t size);
uint32_t hakios_gpu_submit(const uint64_t * addresses, const uint32_t * words, uint32_t count);
extern uint32_t gpu_log;
bool hakios_gpu_done(uint32_t fence);
uint32_t hakios_gpu_last(void);
void hakios_gpu_worked(uint64_t * microseconds, uint32_t * submissions, uint32_t by[7]);
void hakios_gpu_report(const char * why);
bool vayu_gpu_irq_on(void);
void hakios_gpu_stop(void);
bool vayu_gpu_recover(void);
void vayu_gpu_wait_tick(uint32_t fence, uint32_t fallback_us);
/* iokit/Kernel/arm/SweetSurface.cpp: the shared events tied to a fence (vayu_surface_ev27=1 vayu_gpu_irq=1) */
void sweet_event_fence_drain(void);
void hakios_tl(const char * format, ...) __printflike(1, 2);

void hakios_gpu_for_device(void * start, uint64_t size);
void hakios_gpu_for_cpu(void * start, uint64_t size);
/* bsd/kern/kern_proc.c: the pid of the process on this processor (the "pid %d" of the trace lines) */
int proc_selfpid(void);
/* bsd/kern/kern_proc.c, bsd/sys/proc.h:278: and its name, for the line that says who opened the accelerator */
void proc_selfname(char * buffer, int size);

void HakiosGPUStart(void);
void HakiosGPUStop(void);
void HakiosAcceleratorStart(void);
bool HakiosGPUFillSurface(uint32_t surface, uint32_t * fence);
void sweet_fb_vayu_show(const uint8_t * pixels, uint32_t width, uint32_t height, uint32_t rowBytes);
}

#include "arm/SweetSurface.h"
/* the two switches of this path -- vayu_gpu_fair_ms and vayu_gpu_sel_flush -- and the decisions they are made of */
#include "vayu_gpu_fair.h"

/*
 * Every line of this file also goes to the loader's log, which is the one a run's log keeps: IOLog
 * alone does not reach it (MiniIOMobileFramebuffer.cpp says the same at its top, and the TEST5Q run
 * with 2.8 million lines has not one "HakiosGPU:" line in it while it has every printf of bsd/dev/).
 * The five-second summary below is the only place the GPU's own work per submission is written down
 * ("the GPU worked %llu us on each of %u", with the 0.1/0.25/0.5/1/2/4 ms buckets, the cache pushes
 * and the waits), and a display whose frames come late cannot be told from a window server that asks
 * for them late without it: T120b.
 */
static void gpuLog(const char * format, ...) __printflike(1, 2);
static void
gpuLog(const char * format, ...)
{
	char line[512];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	(IOLog)("%s", line);                    /* (in parentheses: IOLog is this, below; the console reaches the loader's log) */
}
#define IOLog(...)      gpuLog(__VA_ARGS__)

/*
 * The switches the iOS 27 window server needed (all default 0: off, read once each -- a boot does not change its mind,
 * and with them off every branch below is the one the base tree takes):
 *
 *  vayu_metal27_fix=1  publish the accelerator as the AGXAccelerator subclass, which is still an IOAcceleratorES
 *                      (IOServiceMatching matches a service by its class and by its superclasses), so that iOS 27's
 *                      second probe -- the IOServiceMatching("AGXAccelerator") that answered "none" in every iOS 27
 *                      run while IOServiceMatching("IOAcceleratorES") answered "1 found" -- finds the service too.
 *                      With metal_trace=1 as well, the log then says who opens the accelerator and who opens
 *                      HakiosGPU: the two steps that came after the match and never happened in those runs.
 *                      It also gives the accelerator a newUserClient() of its own (HakiosAccelUserClient), which is the
 *                      open that followed the match and was answered kIOReturnUnsupported -- served only with
 *                      vayu_metal27_client=1 (below): with the argument at 0 the accelerator answers as the base tree
 *                      does, whatever this one is set to.
 *  vayu_metal27_client=1
 *                      the accelerator's own user client is served: types 0, 1 and 5 are opened (a light IOUserClient,
 *                      HakiosAccelUserClient, which names the process and refuses its requests once each), the open
 *                      that the window server made after the match and got kIOReturnUnsupported for. Needs
 *                      vayu_metal27_fix=1; default 0, and then every open is refused exactly as the base tree refuses
 *                      it -- which is what the 60 FPS run of i27-f12-metal-trace-1 had.
 *  vayu_gpu_fair_ms=N  the GPU's frame pacing (vayu_gpu_fair.h): the ring is one and the 3D core does not preempt it,
 *                      so a program that hands it frame after frame (the wallpaper's 40-55 ms ones, a widget) has the
 *                      window server's frames wait behind all of them. Every program but the window server
 *                      (backboardd, WindowServer, SpringBoard: never held back) then submits only once its own last
 *                      submission is done, or N ms have gone by. N is clamped to 0..200; 0 is the default (off) and 30
 *                      is the recommended value (the reference's own), and with 0 no submission waits for anything.
 *                      The wait is taken with gGPULock let go of -- waiting with it held is a deadlock, the window
 *                      server's submission being what wants the lock. Read here and nowhere else (the reference's
 *                      board/adreno.c also keeps a kern.hakios.gpu_fair_ms sysctl; this tree has no such thing yet).
 *  vayu_gpu_sel_flush=1
 *                      the selective push out of this processor's cache (vayu_gpu_fair.h): a buffer the GPU only reads
 *                      (MSM_BO_GPU_READONLY, or a submission that names it MSM_SUBMIT_BO_READ and not ..._WRITE) is
 *                      pushed when it is imported and not again until something has written it. 0 by default, and
 *                      then every buffer a submission names is pushed, exactly as before. The line
 *                      "gpu-fair: ..." says how much was pushed and how much was skipped, once in five seconds.
 *  vayu_gpu_perf27=1   the window server's frame at 60-80 FPS: the ring gives a submission room for 30 ms instead of
 *                      2 s (bsd/dev/vayu_adreno.c, the same argument), a buffer given back with the GPU still at it
 *                      reaps the queue instead of waiting a second in it, kept buffers are given up after 30 s
 *                      instead of 60 and each is a quarter of the pool's cap, and the framebuffer's zero-copy scanout
 *                      (SweetFramebuffer.cpp, sweet_fb_vayu_config) shows a contiguous full-screen surface without
 *                      fb_zero=1.
 *
 * The accelerator's client (HakiosAccelUserClient, above) has three more, all default 0, and with them off it serves
 * the four answers it always did and refuses everything else exactly as before:
 *  vayu_metal27_shmem=1  selector 2's shared memory is real: the client may map the page (IOConnectMapMemory, memory
 *                      type 0 or 1) and, while the GPU is up, the page is mapped in the GPU's address space, whose
 *                      address is the number selector 2 reports at 0x00. The name of the test event
 *                      IOAccelDeviceTestEvent calls is written only into IOAccelerator's 0x258-byte form of the answer
 *                      -- never into IOGPU's 0x218-byte one (iOS 27 asks 536 bytes), where 0x18 is inside the
 *                      stamp-segment offsets (hakios.macgpu.cpp's reading of 22F66).
 *  vayu_metal27_shmem_kb=N  ... the page's size, 4 KB unless this says 1 to 64.
 *  vayu_metal27_desc=1   the same answers when the caller hands its structure over out of line, in the memory
 *                      descriptor IOExternalMethodArguments carries for it (structureOutputDescriptor).
 *  vayu_metal27_stamps=1  the shared-memory page gets one real stamp segment at offset 0x100 (selector 2 reports
 *                      count 1 at 0x08 and offset 0x100 at 0x0c), and the 32-bit word there is advanced only when
 *                      Adreno completes a real fence (hakios_gpu_done() true). Default 0.
 */
static bool
gpuSwitch(const char * name)
{
	static int metal27 = -1, perf27 = -1, trace = -1;
	int * known;
	uint32_t value = 0;

	if (strcmp(name, "vayu_metal27_fix") == 0) {
		known = &metal27;
	} else if (strcmp(name, "vayu_gpu_perf27") == 0) {
		known = &perf27;
	} else if (strcmp(name, "metal_trace") == 0) {
		known = &trace;
	} else {
		return PE_parse_boot_argn(name, &value, sizeof(value)) && value != 0;
	}
	if (*known < 0) {
		*known = (PE_parse_boot_argn(name, &value, sizeof(value)) && value != 0) ? 1 : 0;
	}
	return *known == 1;
}

/* The number an argument carries, 0 when it is not there (gpuSwitch() is its "is it on" form). */
static uint32_t
gpuNumber(const char * name)
{
	uint32_t value = 0;

	(void) PE_parse_boot_argn(name, &value, sizeof(value));
	return value;
}

/* The lines that say which process took which step between the accelerator and the panel (metal_trace=1). */
static bool
gpuTrace(void)
{
	static int on = -1;

	if (on < 0) {
		on = (gpuSwitch("metal_trace") || gpuSwitch("vayu_metal27_fix")) ? 1 : 0;
	}
	return on == 1;
}

/* Linux's include/uapi/drm/msm_drm.h and drm.h: the requests' numbers and structures. */
enum {
	kDrmGemClose            = 0x09,
	kMsmGetParam            = 0x40,
	kMsmSetParam            = 0x41,
	kMsmGemNew              = 0x42,
	kMsmGemInfo             = 0x43,
	kMsmGemCpuPrep          = 0x44,
	kMsmGemCpuFini          = 0x45,
	kMsmGemSubmit           = 0x46,
	kMsmWaitFence           = 0x47,
	kMsmGemMadvise          = 0x48,
	kMsmSubmitQueueNew      = 0x4a,
	kMsmSubmitQueueClose    = 0x4b,
	kMsmSubmitQueueQuery    = 0x4c,
	kHakiosSurface         = 0x7e,         /* ours: an IOSurface's memory as a buffer */
	kHakiosShow            = 0x7f,         /* ours: pixels of the caller's onto the panel, to see a test's result */
};

struct msm_timespec {
	int64_t seconds, nanoseconds;           /* of the clock that goes on while the machine sleeps */
};
struct msm_param {
	uint32_t pipe, param;
	uint64_t value;
	uint32_t len, pad;
};
struct msm_gem_new {
	uint64_t size;
	uint32_t flags, handle;
};
struct msm_gem_info {
	uint32_t handle, info;
	uint64_t value;
	uint32_t len, pad;
};
struct msm_gem_cpu_prep {
	uint32_t handle, op;
	struct msm_timespec timeout;
};
struct msm_gem_submit_cmd {
	uint32_t type, submit_idx, submit_offset, size, pad, nr_relocs;
	uint64_t relocs;
};
struct msm_gem_submit_bo {
	uint32_t flags, handle;
	uint64_t presumed;
};
struct msm_gem_submit {
	uint32_t flags, fence, nr_bos, nr_cmds;
	uint64_t bos, cmds;
	int32_t fence_fd;
	uint32_t queueid;
	uint64_t in_syncobjs, out_syncobjs;
	uint32_t nr_in_syncobjs, nr_out_syncobjs, syncobj_stride, pad;
};
struct msm_wait_fence {
	uint32_t fence, flags;
	struct msm_timespec timeout;
	uint32_t queueid;
};
struct msm_gem_madvise {
	uint32_t handle, madv, retained;
};
struct msm_submitqueue {
	uint32_t flags, prio, id;
};
struct msm_submitqueue_query {
	uint64_t data;
	uint32_t id, param, len, pad;
};
struct drm_gem_close {
	uint32_t handle, pad;
};
struct hakios_surface {
	uint32_t surface;                       /* the IOSurface's ID */
	uint32_t handle;                        /* kHakiosDescribe: no buffer is wanted; else, back: the buffer, */
	uint64_t size;                          /* how big it is, */
	uint32_t offset, rowBytes;              /* where the pixels start in it and how long a row of them is, */
	uint32_t width, height, pixelFormat, planes;    /* and what they are */
};
struct hakios_show {
	uint64_t pixels;
	uint32_t width, height, rowBytes, pad;
};

#define kHakiosDescribe        0xffffffffu

#define MSM_INFO_GET_OFFSET     0
#define MSM_INFO_GET_IOVA       1
#define MSM_INFO_SET_NAME       2
#define MSM_INFO_GET_FLAGS      5
#define MSM_BO_GPU_READONLY     0x00000002
#define MSM_PREP_NOSYNC         0x04
#define MSM_SUBMIT_BO_READ      0x0001          /* a submission names it for the GPU to read */
#define MSM_SUBMIT_BO_WRITE     0x0002          /* ... and for the GPU to write (sel_flush's read-only test: neither) */
#define MSM_SUBMIT_CMD_BUF      1
#define MSM_SUBMIT_FENCE_FD_OUT 0x20000000

#define GPU_BUFFERS             8192            /* a client's, at most */
#define GPU_BUFFER_MAX          (256u << 20)
#define GPU_SUBMIT_CMDS         128
#define GPU_SUBMIT_BOS          8192
#define GPU_PATIENCE_MS         5000            /* for a buffer or a submission that somebody waits for without a limit */
#define GPU_ASK_AGAIN_US        200             /* while waiting for the core: how long between two looks at how far it is */
#define GPU_PUSH_AGAIN_MS       4               /* a surface is pushed out of the cache again for a submission this long after the last */

static IOLock * gGPULock;                       /* around everything that is the GPU's (hakios_gpu_...) */
static bool gGPUReported;
static bool gGPUCached;                         /* boot-arg gpu_cached=1 */
/*
 * vayu_gpu_fair_ms=N and vayu_gpu_sel_flush=1 (the block at the top of the file, and vayu_gpu_fair.h for the whole of
 * the policy). Either of them 0 -- the default -- and no branch below does anything the base tree does not.
 */
static vayu_gpu_fair gGPUFair;
static bool gGPUFairOn;                         /* either of the two, as the boot arguments left them */

/* The policy's clock: this processor's, in nanoseconds (the five-second window of its line). */
static uint64_t
gpuFairNow(void * context)
{
	uint64_t nanoseconds = 0;

	(void) context;
	absolutetime_to_nanoseconds(mach_absolute_time(), &nanoseconds);
	return nanoseconds;
}

/* ... and its fence test: the word the 3D core writes when it is done with a submission (vayu_adreno.c). */
static int
gpuFairDone(uint32_t fence, void * context)
{
	(void) context;
	return hakios_gpu_done(fence) ? 1 : 0;
}

/* What the last seconds' submissions were and cost here, for the log. */
static struct {
	uint64_t since, flushing, waiting, taking;      /* times of the processor's clock */
	uint64_t flushed;                       /* bytes sent out of the cache */
	uint32_t submissions, commands, buffers, surfaces, waits, over;
	uint32_t made, given_again;             /* buffers of their own made for programs, and of those kept ones given again */
	uint64_t making;                        /* ... and the time it took to make the others */
} gGPUStat;

/* Wait for the 3D core to be done with submission `fence`; with the lock held, which is let go of while waiting. */
static bool
gpuWait(uint32_t fence, uint64_t milliseconds)
{
	uint64_t began = mach_absolute_time(), patience;

	nanoseconds_to_absolutetime(milliseconds * NSEC_PER_MSEC, &patience);
	for (bool waited = false;; waited = true) {
		if (hakios_gpu_done(fence)) {
			if (waited) {
				gGPUStat.waits++;
				gGPUStat.waiting += mach_absolute_time() - began;
			}
			return true;
		}
		if (mach_absolute_time() - began >= patience || gGPUReported) {
			break;                  /* (a GPU that has stopped answering is not waited for again) */
		}
		IOLockUnlock(gGPULock);
		vayu_gpu_wait_tick(fence, GPU_ASK_AGAIN_US);    /* (the core's interrupt, or the same sleep) */
		IOLockLock(gGPULock);
	}
	if (milliseconds >= 1000 && !gGPUReported) {
		gGPUReported = true;
		hakios_gpu_report("no answer");
	}
	return false;
}

/*
 * Wait for the 3D core to be done with submission `fence`, with no lock held: what the display's
 * driver does with a frame (MiniIOSurfaceDrawn). A client's submission holds the clients' lock
 * while it waits for room in the ring (up to two seconds, hakios_gpu_submit) and while it pushes
 * its memory out of the cache; a frame that waited behind that would be shown half drawn, or late
 * enough that the next one is. The fence is a word in memory the core writes: asking it again is
 * what a wait is here, and with vayu_gpu_irq=1 the core's own interrupt ends the sleep as soon as
 * the word has landed (vayu_gpu_wait_tick, bsd/dev/vayu_adreno.c).
 */
static bool
gpuWaitFree(uint32_t fence, uint64_t milliseconds)
{
	uint64_t began = mach_absolute_time(), patience;

	nanoseconds_to_absolutetime(milliseconds * NSEC_PER_MSEC, &patience);
	for (bool waited = false;; waited = true) {
		if (hakios_gpu_done(fence)) {
			if (waited && gGPULock != NULL) {
				IOLockLock(gGPULock);           /* (only to count it) */
				gGPUStat.waits++;
				gGPUStat.waiting += mach_absolute_time() - began;
				IOLockUnlock(gGPULock);
			}
			return true;
		}
		if (mach_absolute_time() - began >= patience || gGPUReported) {
			break;                  /* (a GPU that has stopped answering is not waited for again) */
		}
		vayu_gpu_wait_tick(fence, GPU_ASK_AGAIN_US);    /* (the core's interrupt, or the same sleep) */
	}
	return false;
}

/*
 * The watchdog's (bsd/dev/vayu_adreno.c, vayu_gpu_watchdog=1): a core that has stopped answering is restarted with the
 * clients' lock held, so no submission of anybody's is in the ring while its registers are reset. A waiter that had
 * given the GPU up for dead (gGPUReported) may wait again once the core runs.
 */
extern "C" bool
hakios_gpu_recover(void)
{
	bool ok;

	if (!hakios_gpu_ready() || gGPULock == NULL) {
		return false;
	}
	IOLockLock(gGPULock);
	ok = vayu_gpu_recover();
	IOLockUnlock(gGPULock);
	if (ok) {
		gGPUReported = false;
	}
	return ok;
}

/*
 * Boot-arg touch_lat=1: a line for every wait of a program's for the GPU that took a millisecond or
 * more ("tl: f KIND US at US"), for telling apart what holds a frame up (tools/frames.py).
 */
static TUNABLE(uint32_t, gWaitLines, "touch_lat", 0);

static void
slowWait(const char * kind, uint64_t began)
{
	uint64_t now = mach_absolute_time(), ns, at;

	if (!gWaitLines) {
		return;
	}
	absolutetime_to_nanoseconds(now - began, &ns);
	if (ns >= NSEC_PER_MSEC) {
		absolutetime_to_nanoseconds(now, &at);
		hakios_tl("tl: f %s %llu at %llu\n", kind, ns / 1000, at / 1000);
	}
}

/* How long from now a time of msm's is, in milliseconds; 0: now or past. */
static uint64_t
millisecondsUntil(const struct msm_timespec * when)
{
	uint64_t now;
	int64_t left;

	absolutetime_to_nanoseconds(mach_continuous_time(), &now);
	left = when->seconds * (int64_t) NSEC_PER_SEC + when->nanoseconds - (int64_t) now;
	if (left <= 0) {
		return 0;
	}
	return (uint64_t) left / NSEC_PER_MSEC > GPU_PATIENCE_MS ? GPU_PATIENCE_MS : (uint64_t) left / NSEC_PER_MSEC;
}

/*
 * A wait that was to end at a time that had passed when it was asked for, and the GPU was not
 * done: whoever asked goes on as if it were (a picture is shown half drawn). That is what comes
 * of a caller whose clock is not this one, so the first few are told.
 */
static void
waitOver(const struct msm_timespec * when, uint32_t fence)
{
	static uint32_t told;
	uint64_t now;

	gGPUStat.over++;
	if (told < 4) {
		told++;
		absolutetime_to_nanoseconds(mach_continuous_time(), &now);
		IOLog("HakiosGPU: a wait for submission %u, which is not done, until %lld.%09lld s, asked for at %llu.%09llu s: "
		    "over before it began\n", fence, when->seconds, when->nanoseconds, now / NSEC_PER_SEC, now % NSEC_PER_SEC);
	}
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class HakiosGPU : public IOService
{
	OSDeclareDefaultStructors(HakiosGPU);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosGPU, IOService);

bool
HakiosGPU::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "HakiosGPUUserClient");
	setName("HakiosGPU");
	registerService();
	return true;
}

/*
 * The accelerator's own user client (only ever made with vayu_metal27_fix=1 and vayu_metal27_client=1, below).
 *
 * Metal's step after IOServiceMatching("AGXAccelerator") is IOServiceOpen() of the service it found, and on the real
 * hardware that open names one of the accelerator's device clients: type 0 the GPU's own, type 1 the shared
 * accelerator port a process passes to its plug-in, type 5 the device client IOAccelerator.framework's
 * IOAccelDeviceCreate opens (macOS's AGXAccelerator, hakios.macgpu.cpp's AGXDeviceUserClient, serves 0 and 5 the same
 * way). Here there was no newUserClient() on the accelerator at all, so every one of them was IOService's own answer,
 * kIOReturnUnsupported -- the "IOK backboardd: open AGXAccelerator type 1 -> 0xe00002c7" line of i27-f12-metal-trace-1,
 * one step after the match that vayu_metal27_fix=1 had just made answer.
 *
 * This client is the door only: the connection is made, named in the log and closed with the process that made it, so
 * the window server's open has something to hold; what such a client asks through it is not served yet -- each
 * selector is said once, with the client's name, pid and type, so that the next run's log says which requests of the
 * accelerator's protocol the window server actually makes. Nothing here can panic and nothing is shared: no memory is
 * handed out, no register is read, no lock is taken.
 */
class HakiosAccelUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(HakiosAccelUserClient);

	UInt32                  fType;          /* the type the process opened with (0, 1 or 5; 2 with vayu_metal27_client=2) */
	char                    fName[32];      /* its name, for the log */
	IOBufferMemoryDescriptor * fShmem;      /* vayu_metal27_shmem=1: the page selector 2 reports (NULL: not made yet) */
	uint64_t                fShmemGPU;      /* ... its address in the GPU's address space (0: the GPU is not up) */
	uint64_t                fShmemBytes;    /* ... its size in bytes */
	bool                    fShmemMapped;   /* ... and whether a client has mapped it once (one line, not one a map) */
	mach_port_t             fPort;          /* vayu_metal27_stamps=1: client notification port */

	IOBufferMemoryDescriptor * shmemPage(void);
	IOReturn outOfLine(uint32_t selector, IOExternalMethodArguments * args);

public:
	using IOUserClient::initWithTask;       /* (the three-argument overload of 12377's header, hidden otherwise) */
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory) APPLE_KEXT_OVERRIDE;
	virtual IOReturn registerNotificationPort(mach_port_t port, UInt32 type,
	    io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
	mach_port_t stampPort(void) const { return fPort; }
};

OSDefineMetaClassAndStructors(HakiosAccelUserClient, IOUserClient);

#define GPU_ACCEL_STAMP_OFFSET  0x100u
#define GPU_ACCEL_STAMP_SLOTS   16

struct gpu_accel_stamp_slot {
	HakiosAccelUserClient *      client;
	IOBufferMemoryDescriptor *   shmem;
	volatile uint32_t *          word;
	uint32_t                     last;
};

static struct gpu_accel_stamp_slot gAccelStampSlots[GPU_ACCEL_STAMP_SLOTS];
static uint32_t gAccelStampFence;
static uint32_t gAccelStampCompleted;
static bool     gAccelStampStarted;

static bool gpuStampOn(void);
static void gpuStampNoteFenceLocked(uint32_t fence);
static bool gpuStampAttach(HakiosAccelUserClient * client, IOBufferMemoryDescriptor * page, uint64_t bytes);
static void gpuStampDetachLocked(HakiosAccelUserClient * client);
static void gpuStampPublish(uint32_t fence);
static void gpuStampWorker(void * arg, wait_result_t wr);

bool
HakiosAccelUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	fType = type;
	fName[0] = 0;
	proc_selfname(fName, (int) sizeof(fName));
	fShmem = NULL;
	fShmemGPU = 0;
	fShmemBytes = 0;
	fShmemMapped = false;
	fPort = MACH_PORT_NULL;
	return true;
}

/* IOServiceOpen's connection closed, or the process is gone: the client goes with it, as HakiosGPU's does. */
IOReturn
HakiosAccelUserClient::clientClose(void)
{
	if (gpuTrace()) {
		IOLog("HakiosGPU: %s[%d] closes the accelerator's type %u client\n", fName, proc_selfpid(), (unsigned) fType);
	}
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

/* (defined with the GPU's own buffers, below: the accelerator's page is mapped the way a drawing buffer is) */
static uint64_t fillMap(IOMemoryDescriptor * memory, uint64_t size);

/*
 * vayu_metal27_shmem=1: the page the accelerator's client reports in selector 2, made on first use. It is the kernel's
 * own memory (a buffer descriptor, wired) and, while the GPU is up, it is entered once in the GPU's address space the
 * way a drawing buffer is -- no register is read and nothing is submitted. clientMemoryForType() below hands it to the
 * caller. With the argument off this answers NULL, and every branch that would use it is the one the base tree takes.
 */
IOBufferMemoryDescriptor *
HakiosAccelUserClient::shmemPage(void)
{
	uint32_t kb = 4;
	IOBufferMemoryDescriptor * page = NULL;

	if (!gpuSwitch("vayu_metal27_shmem")) {
		return NULL;
	}
	if (fShmem != NULL) {
		return fShmem;
	}
	if (gGPULock == NULL) {
		return NULL;
	}
	(void) PE_parse_boot_argn("vayu_metal27_shmem_kb", &kb, sizeof(kb));
	if (kb < 1 || kb > 64) {
		kb = 4;
	}
	IOLockLock(gGPULock);
	if (fShmem != NULL) {
		page = fShmem;
		IOLockUnlock(gGPULock);
		return page;
	}
	page = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, (vm_size_t) kb * 4096,
	    PAGE_SIZE);
	if (page == NULL) {
		IOLockUnlock(gGPULock);
		IOLog("HakiosGPU: %s[%d] type %u: no %u bytes for the accelerator's shared memory\n", fName, proc_selfpid(),
		    (unsigned) fType, (unsigned) (kb * 4096));
		return NULL;
	}
	fShmem = page;
	fShmemBytes = (uint64_t) kb * 4096;
	bzero(page->getBytesNoCopy(), (size_t) fShmemBytes);
	fShmemGPU = (hakios_gpu_ready() ? fillMap(page, fShmemBytes) : 0);
	IOLockUnlock(gGPULock);
	if (gpuStampAttach(this, page, fShmemBytes)) {
		IOLog("HakiosGPU: %s[%d] type %u: stamps on, word at +%#x of the accelerator's shared memory\n", fName,
		    proc_selfpid(), (unsigned) fType, GPU_ACCEL_STAMP_OFFSET);
	}
	IOLog("HakiosGPU: %s[%d] type %u: the accelerator's shared memory is %llu bytes at %p, GPU address %#llx\n", fName,
	    proc_selfpid(), (unsigned) fType, (unsigned long long) fShmemBytes, page->getBytesNoCopy(),
	    (unsigned long long) fShmemGPU);
	return page;
}

/* The client is going: the page and its mapping go with it. */
void
HakiosAccelUserClient::free(void)
{
	mach_port_t oldPort = MACH_PORT_NULL;

	if (gGPULock != NULL) {
		IOLockLock(gGPULock);
		gpuStampDetachLocked(this);
		if (fShmem != NULL && fShmemGPU != 0) {
			hakios_gpu_unmap(fShmemGPU, fShmemBytes);
			hakios_gpu_address_free(fShmemGPU, fShmemBytes);
			fShmemGPU = 0;
		}
		oldPort = fPort;
		fPort = MACH_PORT_NULL;
		IOLockUnlock(gGPULock);
	}
	if (oldPort != MACH_PORT_NULL) {
		releaseNotificationPort(oldPort);
	}
	if (fShmem != NULL) {
		OSSafeReleaseNULL(fShmem);
		fShmemBytes = 0;
	}
	IOUserClient::free();
}

/*
 * vayu_metal27_shmem=1 (default 0: IOUserClient's own answer, which is what every run so far got): the page selector 2
 * reports, mapped into the caller's task. Memory types 0 and 1 are served -- the two numbers the device clients of
 * IOAccelerator and IOGPU have been seen to ask for -- and a client's first map is said, because the address it is
 * given is the one number of selector 2's answer this port cannot work out on its own.
 */
IOReturn
HakiosAccelUserClient::clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory)
{
	IOBufferMemoryDescriptor * page;

	if (!gpuSwitch("vayu_metal27_shmem") || type > 1 || options == NULL || memory == NULL) {
		return IOUserClient::clientMemoryForType(type, options, memory);
	}
	page = shmemPage();
	if (page == NULL) {
		return kIOReturnNoMemory;
	}
	page->retain();
	*memory = page;
	*options = 0;
	if (!fShmemMapped) {
		fShmemMapped = true;
		IOLog("HakiosGPU: %s[%d] type %u maps the accelerator's shared memory (memory type %u, %llu bytes)\n", fName,
		    proc_selfpid(), (unsigned) fType, (unsigned) type, (unsigned long long) fShmemBytes);
	}
	return kIOReturnSuccess;
}

IOReturn
HakiosAccelUserClient::registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon)
{
	mach_port_t old = MACH_PORT_NULL;

	if (!gpuStampOn()) {
		return IOUserClient::registerNotificationPort(port, type, refCon);
	}
	if (gGPULock == NULL) {
		return kIOReturnNotReady;
	}
	IOLockLock(gGPULock);
	old = fPort;
	fPort = port;
	IOLockUnlock(gGPULock);
	if (old != MACH_PORT_NULL) {
		releaseNotificationPort(old);
	}
	return kIOReturnSuccess;
}

/*
 * The accelerator's protocol as it is asked for: said once per selector and refused. The requests of the real
 * AGXAccelerator clients are Apple's GPU's, and no answer of theirs is known to this port, so a run's log first names
 * the handful the window server makes -- which is what the client of the next patch serves. dispatch, target and
 * reference are IOService's own (there is no dispatch table here).
 */
enum {
	kHakiosAccelGetConfig   = 0,
	kHakiosAccelGetName     = 1,
	kHakiosAccelGetShmem    = 2,
	kHakiosAccelGetDeviceInfo = 4,
	kHakiosAccelSetAPIIOGPU = 7,
	kHakiosAccelSetAPI      = 9,
};

IOReturn
HakiosAccelUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	static uint32_t said;           /* the selectors refused so far, a bit each (0 to 31) */
	static uint32_t served;         /* the selectors served so far, a bit each (0 to 31) */
	uint8_t * out = (uint8_t *) args->structureOutput;
	uint32_t size = args->structureOutputSize;

	(void) dispatch;
	(void) target;
	(void) reference;
	/*
	 * vayu_metal27_desc=1 (default 0: the answer is kIOReturnBadArgument, as it always was): the caller handed its
	 * structure over out of line, in the memory descriptor IOExternalMethodArguments carries for it -- the form the
	 * accelerator's clients of IOAccelerator.framework use for what they take back. The in-band path below is
	 * untouched by this.
	 */
	if (out == NULL && args->structureOutputDescriptor != NULL && gpuSwitch("vayu_metal27_desc")) {
		return outOfLine(selector, args);
	}
	switch (selector) {
	case kHakiosAccelGetConfig:
		if (out == NULL || size < 0x40) {
			return kIOReturnBadArgument;
		}
		bzero(out, size);
		*(uint32_t *) (out + 0x18) = 1; /* AGX_ACCEL_ID */
		if (!(os_atomic_or_orig(&served, 1u << selector, relaxed) & (1u << selector))) {
			IOLog("HakiosGPU: %s[%d] type %u sel 0 (GetConfig %u B): served\n", fName, proc_selfpid(), (unsigned) fType, size);
		}
		return kIOReturnSuccess;
	case kHakiosAccelGetName:
		if (out == NULL || size == 0) {
			return kIOReturnBadArgument;
		}
		bzero(out, size);
		strlcpy((char *) out, "HakiOS Adreno 640", size);
		if (!(os_atomic_or_orig(&served, 1u << selector, relaxed) & (1u << selector))) {
			IOLog("HakiosGPU: %s[%d] type %u sel 1 (GetName %u B): served\n", fName, proc_selfpid(), (unsigned) fType, size);
		}
		return kIOReturnSuccess;
	case kHakiosAccelGetShmem:
		if (out == NULL || size < 0x18) {
			return kIOReturnBadArgument;
		}
		bzero(out, size);
		/*
		 * The answer's first 0x18 bytes are its header -- the shared memory's address, the number of stamp segments
		 * and their offsets -- and the name IOAccelDeviceTestEvent calls comes after it, in IOAccelerator's own
		 * 0x258-byte form only (hakios.macgpu.cpp's reading of 22F66). Until this patch the name went into every
		 * answer of 0x58 bytes or more, which is inside IOGPU's 0x218-byte form's offset table -- and 536 bytes is
		 * exactly what iOS 27 asks for. vayu_metal27_shmem=1 moves the threshold to IOAccelerator's own and puts the
		 * page's GPU address in the header; off, the answer is byte for byte what it has always been.
		 */
		if (size >= (gpuSwitch("vayu_metal27_shmem") ? 0x258u : 0x58u)) {
			strlcpy((char *) out + 0x18, "IOAccelDeviceTestEventFast", 0x40);
		}
		if (gpuSwitch("vayu_metal27_shmem")) {
			IOBufferMemoryDescriptor * page = shmemPage();

			if (page != NULL) {
				memcpy(out + 0x00, &fShmemGPU, sizeof(fShmemGPU));
				if (gpuStampOn()) {
					uint32_t count = 1, offset = GPU_ACCEL_STAMP_OFFSET;
					memcpy(out + 0x08, &count, sizeof(count));
					memcpy(out + 0x0c, &offset, sizeof(offset));
				}
			}
		}
		if (!(os_atomic_or_orig(&served, 1u << selector, relaxed) & (1u << selector))) {
			IOLog("HakiosGPU: %s[%d] type %u sel 2 (GetShmem %u B): served\n", fName, proc_selfpid(), (unsigned) fType, size);
		}
		return kIOReturnSuccess;
	case kHakiosAccelGetDeviceInfo:
		if (out == NULL || size < 32) {
			return kIOReturnBadArgument;
		}
		bzero(out, size);
		if (!(os_atomic_or_orig(&served, 1u << selector, relaxed) & (1u << selector))) {
			IOLog("HakiosGPU: %s[%d] type %u sel 4 (GetDeviceInfo %u B): served\n", fName, proc_selfpid(), (unsigned) fType, size);
		}
		return kIOReturnSuccess;
	case kHakiosAccelSetAPIIOGPU:
	case kHakiosAccelSetAPI: {
		char api[33];
		uint32_t length = args->structureInputSize;

		bzero(api, sizeof(api));
		if (args->structureInput != NULL && length > 0 && length <= 32) {
			memcpy(api, args->structureInput, length);
		} else if (args->structureInput != NULL || args->structureInputDescriptor == NULL ||
		    !gpuSwitch("vayu_metal27_desc")) {
			break;                          /* (the in-band path, exactly as before) */
		} else {
			/* vayu_metal27_desc=1: the name arrived in a memory descriptor instead (the out-of-line form) */
			IOMemoryDescriptor * in = args->structureInputDescriptor;

			length = (uint32_t) in->getLength();
			if (length == 0 || length > 32) {
				break;
			}
			if (in->prepare() != kIOReturnSuccess) {
				break;
			}
			in->readBytes(0, api, length);
			in->complete();
		}
		if (!(os_atomic_or_orig(&served, 1u << selector, relaxed) & (1u << selector))) {
			IOLog("HakiosGPU: %s[%d] type %u sel %u (SetAPI %s): served\n", fName, proc_selfpid(), (unsigned) fType,
			    selector, api);
		}
		return kIOReturnSuccess;
	}
	}
	if (selector < 32 && !(os_atomic_or_orig(&said, 1u << selector, relaxed) & (1u << selector))) {
		IOLog("HakiosGPU: %s[%d] asks the accelerator's type %u client for %u (scalars %u in, %u out; structure "
		    "%u in, %u out): not served\n", fName, proc_selfpid(), (unsigned) fType, selector,
		    args->scalarInputCount, args->scalarOutputCount, args->structureInputSize, args->structureOutputSize);
	}
	return kIOReturnUnsupported;
}

/*
 * vayu_metal27_desc=1: the four answers again, with the caller's structure out of line. The same bytes at the same
 * offsets as the in-band path, and what is written back is what the caller's descriptor holds, capped at
 * IOAccelerator's own 0x258-byte form of selector 2's answer.
 */
IOReturn
HakiosAccelUserClient::outOfLine(uint32_t selector, IOExternalMethodArguments * args)
{
	static uint32_t said;                   /* the selectors answered here so far, a bit each (0 to 31) */
	uint8_t answer[0x258];
	IOMemoryDescriptor * out = args->structureOutputDescriptor;
	uint64_t length = out->getLength();
	bool shmem = selector == kHakiosAccelGetShmem;
	IOReturn ret;

	if (length < (shmem ? 0x18u : 0x40u)) {
		return kIOReturnBadArgument;
	}
	if (!shmem && selector != kHakiosAccelGetConfig && selector != kHakiosAccelGetName &&
	    selector != kHakiosAccelGetDeviceInfo) {
		return kIOReturnUnsupported;
	}
	if (length > sizeof(answer)) {
		length = sizeof(answer);
	}
	bzero(answer, sizeof(answer));
	switch (selector) {
	case kHakiosAccelGetConfig: {
		uint32_t id = 1;                                /* AGX_ACCEL_ID, as the in-band answer */

		memcpy(answer + 0x18, &id, sizeof(id));
		break;
	}
	case kHakiosAccelGetName:
		strlcpy((char *) answer, "HakiOS Adreno 640", sizeof(answer));
		break;
	case kHakiosAccelGetShmem:
		if (length >= 0x258) {
			strlcpy((char *) answer + 0x18, "IOAccelDeviceTestEventFast", 0x40);
		}
		if (gpuSwitch("vayu_metal27_shmem")) {
			IOBufferMemoryDescriptor * page = shmemPage();

			if (page != NULL) {
				memcpy(answer + 0x00, &fShmemGPU, sizeof(fShmemGPU));
				if (gpuStampOn()) {
					uint32_t count = 1, offset = GPU_ACCEL_STAMP_OFFSET;
					memcpy(answer + 0x08, &count, sizeof(count));
					memcpy(answer + 0x0c, &offset, sizeof(offset));
				}
			}
		}
		break;
	default:                                                /* kHakiosAccelGetDeviceInfo: nothing but zeroes */
		break;
	}
	ret = out->prepare();
	if (ret != kIOReturnSuccess) {
		return ret;
	}
	out->writeBytes(0, answer, (IOByteCount) length);
	out->complete();
	args->structureOutputDescriptorSize = (IOByteCount) length;
	if (selector < 32 && !(os_atomic_or_orig(&said, 1u << selector, relaxed) & (1u << selector))) {
		IOLog("HakiosGPU: %s[%d] type %u sel %u (%llu B out of line): served\n", fName, proc_selfpid(),
		    (unsigned) fType, selector, (unsigned long long) length);
	}
	return kIOReturnSuccess;
}

/* * * * * * * vayu_metal27_stamps=1: real fence completion -> fShmem stamp word * * * * * * */

static bool
gpuStampOn(void)
{
	static int on = -1;

	if (on < 0) {
		uint32_t v = 0;
		on = (PE_parse_boot_argn("vayu_metal27_stamps", &v, sizeof(v)) && v != 0) ? 1 : 0;
	}
	return on == 1;
}

static void
gpuStampNoteFenceLocked(uint32_t fence)
{
	if (fence == 0 || !gpuStampOn() || gGPULock == NULL) {
		return;
	}
	if ((int32_t)(fence - gAccelStampFence) > 0) {
		gAccelStampFence = fence;
	}
}

static void
gpuStampPublish(uint32_t fence)
{
	mach_port_t ports[GPU_ACCEL_STAMP_SLOTS];
	unsigned int count = 0;

	if (gGPULock == NULL || fence == 0) {
		return;
	}
	IOLockLock(gGPULock);
	if ((int32_t)(fence - gAccelStampCompleted) > 0) {
		gAccelStampCompleted = fence;
	}
	for (unsigned int i = 0; i < GPU_ACCEL_STAMP_SLOTS; i++) {
		struct gpu_accel_stamp_slot * s = &gAccelStampSlots[i];
		uint32_t cur;

		if (s->shmem == NULL || s->word == NULL) {
			continue;
		}
		cur = __atomic_load_n(s->word, __ATOMIC_RELAXED);
		if ((int32_t)(fence - cur) <= 0) {
			continue;
		}
		__atomic_store_n(s->word, fence, __ATOMIC_RELEASE);
		s->last = fence;
		if (s->client != NULL && s->client->stampPort() != MACH_PORT_NULL && count < GPU_ACCEL_STAMP_SLOTS) {
			mach_port_t port = ipc_port_copy_send_mqueue(s->client->stampPort());
			if (IPC_PORT_VALID(port)) {
				ports[count++] = port;
			}
		}
	}
	IOLockUnlock(gGPULock);
	for (unsigned int i = 0; i < count; i++) {
		struct {
			mach_msg_header_t msg;
		} notify;

		bzero(&notify, sizeof(notify));
		notify.msg.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
		notify.msg.msgh_size = sizeof(mach_msg_header_t);
		notify.msg.msgh_remote_port = ports[i];
		(void)mach_msg_send_from_kernel_with_options(&notify.msg, notify.msg.msgh_size,
		    MACH64_SEND_TIMEOUT, MACH_MSG_TIMEOUT_NONE);
		iokit_release_port_send(ports[i]);
	}
}

static void
gpuStampWorker(void * arg, wait_result_t wr)
{
	uint32_t last_published = 0;

	(void)arg;
	(void)wr;
	for (;;) {
		uint32_t fence;

		IOLockLock(gGPULock);
		fence = gAccelStampFence;
		IOLockUnlock(gGPULock);
		if (fence == 0 || fence == last_published) {
			IOSleep(2);
			continue;
		}
		if (!hakios_gpu_done(fence)) {
			vayu_gpu_wait_tick(fence, 200);
			continue;
		}
		gpuStampPublish(fence);
		last_published = fence;
	}
}

static bool
gpuStampAttach(HakiosAccelUserClient * client, IOBufferMemoryDescriptor * page, uint64_t bytes)
{
	uint8_t * base;
	bool ok = false;

	if (!gpuStampOn() || client == NULL || page == NULL || gGPULock == NULL ||
	    bytes < GPU_ACCEL_STAMP_OFFSET + sizeof(uint32_t)) {
		return false;
	}
	base = (uint8_t *)page->getBytesNoCopy();
	if (base == NULL) {
		return false;
	}
	IOLockLock(gGPULock);
	for (unsigned int i = 0; i < GPU_ACCEL_STAMP_SLOTS; i++) {
		struct gpu_accel_stamp_slot * s = &gAccelStampSlots[i];
		if (s->shmem != NULL) {
			continue;
		}
		s->client = client;
		s->shmem = page;
		s->word = (volatile uint32_t *)(base + GPU_ACCEL_STAMP_OFFSET);
		s->last = gAccelStampCompleted;
		__atomic_store_n(s->word, gAccelStampCompleted, __ATOMIC_RELEASE);
		ok = true;
		break;
	}
	if (ok && !gAccelStampStarted) {
		thread_t thread = NULL;
		if (kernel_thread_start(gpuStampWorker, NULL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
			gAccelStampStarted = true;
		} else {
			IOLog("HakiosGPU: vayu_metal27_stamps=1: no stamp worker thread\n");
		}
	}
	IOLockUnlock(gGPULock);
	if (!ok) {
		IOLog("HakiosGPU: vayu_metal27_stamps=1: the stamp table is full (%u slots)\n", GPU_ACCEL_STAMP_SLOTS);
	}
	return ok;
}

static void
gpuStampDetachLocked(HakiosAccelUserClient * client)
{
	for (unsigned int i = 0; i < GPU_ACCEL_STAMP_SLOTS; i++) {
		struct gpu_accel_stamp_slot * s = &gAccelStampSlots[i];
		if (s->client == client) {
			bzero(s, sizeof(*s));
		}
	}
}

/*
 * Metal finds a GPU (MTLRegisterDevices, iOS 16.5 as the daily line's HakiosMetal knows it, and iOS 27 the same way: the
 * iOS side matches IOServiceMatching("IOAcceleratorES"), StarbiteAccelerator.cpp says the same of Scion's 26/27 Metal):
 * the services of class IOAcceleratorES, their MetalPluginName -- /System/Library/Extensions/<name>.bundle -- and
 * MetalPluginClassName, the _MTLDevice subclass sent -initWithAcceleratorPort: with the service. The daily line published
 * it from MiniIOMobileFramebuffer.cpp (publishAccelerator, metal=N); here on the platform beside HakiosGPU, with metal=N
 * (N != 0: HakiosMetal reads N for which processes get a device), from vayu27's AFTER_DEVFS hook (bsd/dev/vayu_gpu_abi.c),
 * GPU or not: HakiosMetalDevice opens HakiosGPU itself, and without one (QEMU) holds its buffers in plain memory.
 * (StarbiteAccelerator.cpp, which defines the same class for the S9, is not built for VAYU.)
 */
class IOAcceleratorES : public IOService
{
	OSDeclareDefaultStructors(IOAcceleratorES);

public:
	virtual bool open(IOService * forClient, IOOptionBits options, void * arg) APPLE_KEXT_OVERRIDE;
	virtual void close(IOService * forClient, IOOptionBits options) APPLE_KEXT_OVERRIDE;
	using IOService::newUserClient;         /* (12377's other overloads of the name, hidden otherwise) */
	virtual IOReturn newUserClient(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties,
	    IOUserClient ** handler) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IOAcceleratorES, IOService);

/*
 * metal_trace=1 (or vayu_metal27_fix=1): who takes the accelerator -- the step between Metal's IOServiceMatching and the
 * plug-in's -initWithAcceleratorPort: that the iOS 27 logs of f12-04 never reached (IOLog's own open lines are the
 * IOKit trace's, which this port writes behind its own switch). Nothing but the line differs from IOService's own.
 */
bool
IOAcceleratorES::open(IOService * forClient, IOOptionBits options, void * arg)
{
	if (!IOService::open(forClient, options, arg)) {
		return false;
	}
	if (gpuTrace()) {
		IOLog("HakiosGPU: the accelerator is opened by pid %d (options %#x): the plug-in is next\n",
		    proc_selfpid(), (unsigned) options);
	}
	return true;
}

void
IOAcceleratorES::close(IOService * forClient, IOOptionBits options)
{
	if (gpuTrace()) {
		IOLog("HakiosGPU: the accelerator is closed by pid %d\n", proc_selfpid());
	}
	IOService::close(forClient, options);
}

/*
 * A process's IOServiceOpen() of the accelerator (AGXAccelerator, which is this class, serves it too by inheritance).
 * The types are the accelerator's own: 0 the GPU's client, 1 the shared accelerator port, 5 IOAccelerator's device
 * client, and -- with vayu_metal27_client=2 -- 2 the context client a Metal driver opens per command context; each gets
 * the light client above, which the connection owns and is released with. Any other type is said once and refused, as
 * IOService's own would refuse it.
 *
 * Two arguments, both default 0, and this is IOService's own answer, exactly, without them (kIOReturnUnsupported: the
 * accelerator has no kIOUserClientClassKey property of its own) -- no run's behavior changes by accident:
 *   vayu_metal27_fix=1     the service that published the accelerator as AGXAccelerator, without which iOS 27's
 *                          window server does not find it at all (file's top);
 *   vayu_metal27_client=1  and only then is a client made. The run that reached 60 FPS (i27-f12-metal-trace-1) reached
 *                          it with the window server's open of type 1 *refused*, so what a served open changes is its
 *                          own variable: a run of vayu_metal27_fix=1 alone is still the base tree's, to the line.
 */
IOReturn
IOAcceleratorES::newUserClient(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties,
    IOUserClient ** handler)
{
	static uint32_t told, toldOther;        /* the types refused so far, a bit each (0 to 31), and how many others */
	HakiosAccelUserClient * client;
	bool context;                           /* vayu_metal27_client=2: type 2 is served too */
	char name[32];

	if (!gpuSwitch("vayu_metal27_fix")) {
		return IOService::newUserClient(owningTask, securityID, type, properties, handler);
	}
	if (!gpuSwitch("vayu_metal27_client")) {
		/*
		 * vayu_metal27_client=0 (the default): the accelerator answers its own newUserClient, and refuses -- which
		 * is what IOService's would have answered, and what every run so far had (the 60 FPS of
		 * i27-f12-metal-trace-1 was reached with the window server's open of type 1 refused). The client is its own
		 * variable, so that a run of vayu_metal27_fix=1 alone is still the base tree's behavior, to the line.
		 */
		static bool said;

		if (!said) {
			said = true;
			IOLog("HakiosGPU: the accelerator's user client is not served (vayu_metal27_client=0, the default): the "
			    "open of type %u is refused as in the base tree\n", (unsigned) type);
		}
		return IOService::newUserClient(owningTask, securityID, type, properties, handler);
	}
	name[0] = 0;
	proc_selfname(name, (int) sizeof(name));
	/*
	 * vayu_metal27_client=2: type 2 is served as well -- the accelerator's context client, the open a Metal driver makes
	 * for a command context (the type table this port's iOS 27 log has: 0 the GPU's own client, 1 the shared port a
	 * process passes to its plug-in, 2 a context, 5 IOAccelerator's device). vayu_metal27_client=1 -- and every run so
	 * far -- serves 0, 1 and 5 and refuses the rest, which is what the 60 FPS run of i27-f12-metal-trace-1 had. The
	 * number and not another argument, so that a run cannot serve a context client while its own type-1 open is still
	 * refused.
	 */
	context = gpuNumber("vayu_metal27_client") >= 2;
	if (type != 0 && type != 1 && type != 5 && !(context && type == 2)) {
		bool say = type < 32 ? !(os_atomic_or_orig(&told, 1u << type, relaxed) & (1u << type)) :
		    os_atomic_inc_orig(&toldOther, relaxed) < 8;

		if (say) {
			IOLog("HakiosGPU: %s[%d] opens the accelerator with type %u: not served (%s)\n", name,
			    proc_selfpid(), (unsigned) type, context ? "types 0, 1, 2 and 5 are" : "types 0, 1 and 5 are");
		}
		return kIOReturnUnsupported;
	}
	/*
	 * IOService's own three steps (IOService::newUserClient's, iokit/Kernel/IOService.cpp: the allocated reference is
	 * the one IOServiceOpen consumes, and is released by it when the connection closes).
	 */
	client = OSTypeAlloc(HakiosAccelUserClient);
	if (client == NULL) {
		return kIOReturnNoMemory;
	}
	if (!client->initWithTask(owningTask, securityID, type, properties)) {
		client->release();
		return kIOReturnBadArgument;
	}
	if (!client->attach(this)) {
		client->release();
		return kIOReturnUnsupported;
	}
	if (!client->start(this)) {
		client->detach(this);
		client->release();
		return kIOReturnUnsupported;
	}
	*handler = client;
	if (gpuTrace()) {
		IOLog("HakiosGPU: %s[%d] opens the accelerator with type %u: the client is made (the step after the match)\n",
		    name, proc_selfpid(), (unsigned) type);
	}
	return kIOReturnSuccess;
}

/* Opt-in (vayu_agx_class=1, default 0): subclass matching IOProviderClass=AGXAccelerator while preserving IOAcceleratorES */
class AGXAccelerator : public IOAcceleratorES
{
	OSDeclareDefaultStructors(AGXAccelerator);
};

OSDefineMetaClassAndStructors(AGXAccelerator, IOAcceleratorES);

void
HakiosAcceleratorStart(void)
{
	IOService * provider = IOService::getPlatform();
	IOAcceleratorES * accelerator;
	uint32_t metal = 0, gles = 0;
	bool gles_on, agx_on, metal27_on;
	static bool once;

	(void) PE_parse_boot_argn("metal", &metal, sizeof(metal));
	gles_on = PE_parse_boot_argn("vayu_gles", &gles, sizeof(gles)) && gles != 0;
	/*
	 * vayu_agx_class=1 (the S9's, kept) or vayu_metal27_fix=1 (iOS 27, file's top): the published service is an
	 * AGXAccelerator, which IOServiceMatching finds by that name and by IOAcceleratorES alike. The iOS 27 runs of
	 * f12-04 ask both -- "IOAcceleratorES -> 1 found" and "AGXAccelerator -> none", in that order, from backboardd --
	 * and a service of the plain class answers the second with nothing.
	 */
	agx_on = gpuSwitch("vayu_agx_class") || gpuSwitch("vayu_metal27_fix");
	metal27_on = gpuSwitch("vayu_metal27_fix");
	if (metal == 0 || once) {
		if (gles_on && !once) {
			IOLog("HakiosGPU: vayu_gles=%u without metal: no accelerator is published, so neither a Metal "
			    "device nor iOS's OpenGL ES renderer on it\n", gles);
		}
		return;
	}
	once = true;
	if (provider == NULL) {
		IOLog("HakiosGPU: metal=%u: no platform to publish the IOAcceleratorES on\n", metal);
		return;
	}
	accelerator = agx_on ? (IOAcceleratorES *)OSTypeAlloc(AGXAccelerator) : OSTypeAlloc(IOAcceleratorES);
	if (accelerator == NULL || !accelerator->init() || !accelerator->attach(provider)) {
		OSSafeReleaseNULL(accelerator);
		IOLog("HakiosGPU: cannot publish the IOAcceleratorES\n");
		return;
	}
	accelerator->setName("HakiosAccelerator");
	accelerator->setProperty("MetalPluginName", "HakiosMetal");
	accelerator->setProperty("MetalPluginClassName", "HakiosMetalDevice");
	accelerator->setProperty("IOGLBundleName", "HakiosMetal");          /* (as Scion's StarbiteAccelerator, iOS 26/27) */
	/*
	 * vayu_gles=1: iOS's OpenGL ES renderer for the programs that make their own EAGLContext. libGFXShared
	 * (gfxGetPlugins) loads /System/Library/Extensions/<name>.bundle, <name> from IOGLESMetalBundleName -- or from
	 * IOGLESBundleName when com.apple.opengl's UseMetal and IOGLESDefaultUseMetal are both off. With neither property
	 * an EAGLContext comes out nil in such a program; the window server is not one (it draws through
	 * libhakios.gl.dylib). AppleMetalGLRenderer is iOS's OpenGL ES 1/2/3 on Metal: it draws with this accelerator's
	 * Metal device.
	 */
	if (gles_on) {
		accelerator->setProperty("IOGLESBundleName", "AppleMetalGLRenderer");
		accelerator->setProperty("IOGLESMetalBundleName", "AppleMetalGLRenderer");
		accelerator->setProperty("IOGLESDefaultUseMetal", true);
	}
	accelerator->setProperty("model", "HakiOS Adreno 640");
	accelerator->registerService();
	IOLog("HakiosGPU: metal=%u: %s HakiosAccelerator published (MetalPluginName HakiosMetal, "
	    "MetalPluginClassName HakiosMetalDevice, IOGLBundleName HakiosMetal, model HakiOS Adreno 640)\n", metal,
	    agx_on ? "AGXAccelerator (still an IOAcceleratorES)" : "IOAcceleratorES");
	if (metal27_on) {
		IOLog("HakiosGPU: vayu_metal27_fix=1: the accelerator answers IOServiceMatching(\"IOAcceleratorES\") and "
		    "IOServiceMatching(\"AGXAccelerator\") alike; its own user client (HakiosAccelUserClient, types 0, 1 "
		    "and 5) is %s; the step after the match (a process's open of it, then HakiosMetal's "
		    "-initWithAcceleratorPort:) is in the log\n", gpuSwitch("vayu_metal27_client") ? "served" :
		    "not served (vayu_metal27_client=0, the default: every open is refused as in the base tree)");
	}
	if (gles_on) {
		IOLog("HakiosGPU: vayu_gles=%u: iOS's OpenGL ES renderer published (IOGLESBundleName and "
		    "IOGLESMetalBundleName AppleMetalGLRenderer, IOGLESDefaultUseMetal)\n", gles);
	}
	accelerator->release();
}

static uint32_t gpuKeptSeconds(void);
static uint64_t gpuKeptPiece(void);

/*
 * vayu_gpu_fair_ms=N and vayu_gpu_sel_flush=1, read once (gpuNumber() and gpuSwitch() are the file's own forms).
 * Both 0 -- what they are unless the boot arguments are there -- leaves gGPUFairOn false and every branch below
 * untaken.
 */
static void
gpuFairSetUp(void)
{
	vayu_gpu_fair_init(&gGPUFair, gpuNumber("vayu_gpu_fair_ms"), gpuSwitch("vayu_gpu_sel_flush") ? 1 : 0,
	    gpuFairNow, gpuFairDone, NULL);
	gGPUFairOn = vayu_gpu_fair_on(&gGPUFair) != 0;
	if (gGPUFairOn) {
		IOLog("HakiosGPU: gpu-fair: fair_ms=%u (0..%u, %u recommended) sel_flush=%d\n", gGPUFair.fair_ms,
		    VAYU_GPU_FAIR_MS_MAX, VAYU_GPU_FAIR_MS_RECOMMENDED, gGPUFair.sel_flush);
	}
}

void
HakiosGPUStart(void)
{
	IOService * provider = IOService::getPlatform();
	HakiosGPU * gpu;
	uint32_t cached = 0;

	gGPUCached = PE_parse_boot_argn("gpu_cached", &cached, sizeof(cached)) && cached != 0;
	gpuFairSetUp();
	gGPULock = IOLockAlloc();
	gpu = OSTypeAlloc(HakiosGPU);
	if (gpu == NULL || provider == NULL || !gpu->init() || !gpu->attach(provider)) {
		OSSafeReleaseNULL(gpu);
		IOLog("HakiosGPU: cannot create the service\n");
		return;
	}
	if (!gpu->start(provider)) {
		gpu->detach(provider);
		IOLog("HakiosGPU: the service did not start\n");
	}
	gpu->release();
	if (gpuSwitch("vayu_gpu_perf27")) {
		IOLog("HakiosGPU: vayu_gpu_perf27=1: a buffer given back with the GPU at it reaps the left queue instead of "
		    "waiting in it, kept buffers are given up after %u s and are at most %llu MB a piece, the ring gives a "
		    "submission 30 ms of room, and the display shows a contiguous full-screen surface without a copy\n",
		    gpuKeptSeconds(), gpuKeptPiece() >> 20);
	}
	if (gpuTrace()) {
		IOLog("HakiosGPU: metal_trace=1: every open of the accelerator and every client of this service is logged "
		    "with its pid\n");
	}
}

/* ---- vayu_gpufb_test=1: the GPU fills a surface (iokit/Kernel/arm/SweetFramebuffer.cpp sweet_fb_vayu_gpu_test) ---- */

#define FILL_CP_MEM_WRITE       0x3d
#define FILL_IB_WORDS_MAX       (512u * 1024)           /* one indirect buffer: well under the CP's 20-bit size */
#define FILL_IBS_MAX            16

static uint32_t
fillParity(uint32_t v)
{
	return 0x9669 >> (0xf & (v ^ v >> 4 ^ v >> 8 ^ v >> 12 ^ v >> 16 ^ v >> 20 ^ v >> 24 ^ v >> 28)) & 1;
}

extern "C" void vayu_crumb(const char *format, ...) __printflike(1, 2);  /* vayu_crumb=1: bsd/sys/vayu_mdp.h */

/*
 * The GPU addresses of a buffer's pages, from byte `from` of the memory on. As before, one getPhysicalSegment() per
 * 4 KB page; with vayu_gpu_mapseg=1 one per physical segment, whose pages follow one another (a pool buffer is one
 * segment, so a BoMap of 8 MB asks the descriptor once instead of 2048 times; the reference's 0042-gpu-map-wait.patch).
 * The same mappings either way. Wired memory, both ends in whole pages; a run shorter than one is refused (as
 * fillMap always did), which a wired buffer never has.
 */
static TUNABLE(uint32_t, gMapSegments, "vayu_gpu_mapseg", 0);

static bool
mapPages(IOMemoryDescriptor * memory, uint64_t from, uint64_t address, uint64_t size, bool read_only)
{
	for (uint64_t offset = 0; offset < size;) {
		IOByteCount length = 0;
		addr64_t phys = memory->getPhysicalSegment(from + offset, &length, kIOMemoryMapperNone);
		uint64_t run = gMapSegments != 0 ? (length & ~4095ull) : 4096;

		if (phys == 0 || length < 4096) {
			return false;
		}
		if (run > size - offset) {
			run = size - offset;
		}
		for (uint64_t page = 0; page < run; page += 4096) {
			if (!hakios_gpu_map(address + offset + page, phys + page, read_only)) {
				return false;
			}
		}
		offset += run;
	}
	return true;
}

/* memory -> GPU addresses (see mapPages); 0: not had. With gGPULock held. */
static uint64_t
fillMap(IOMemoryDescriptor * memory, uint64_t size)
{
	uint64_t address = hakios_gpu_address(size);
	bool mapped = address != 0 && mapPages(memory, 0, address, size, false);

	hakios_gpu_mapped();
	if (!mapped && address != 0) {
		hakios_gpu_unmap(address, size);
		hakios_gpu_address_free(address, size);
		address = 0;
	}
	return address;
}

/*
 * One submission of CP_MEM_WRITE packets, a row each, that write the gradient of sweet_fb_vayu_gpu_pixel() into every
 * pixel of a 32-bit surface; the surface's fence set as SUBMIT sets it; waited for (2 s at most) before the mappings go.
 */
extern "C" bool
HakiosGPUFillSurface(uint32_t id, uint32_t * fenceOut)
{
	SweetSurface * s = sweet_surface_copy(id);
	IOBufferMemoryDescriptor * ib = NULL;
	uint64_t size, ibBytes, surfaceAt = 0, ibAt = 0, addresses[FILL_IBS_MAX];
	uint32_t words[FILL_IBS_MAX], count = 0, fence = 0, * w;
	uintptr_t px;
	bool ok = false;

	*fenceOut = 0;
	if (s == NULL || !hakios_gpu_ready() || gGPULock == NULL) {
		OSSafeReleaseNULL(s);
		return false;
	}
	px = s->kernelAddress();
	size = round_page_64(s->allocSize);
	if (px == 0 || s->memory == NULL || s->bytesPerElement != 4 || s->planeCount != 0 || s->width == 0 ||
	    s->width + 2 > 0x3fff || size > s->memory->getLength()) {
		IOLog("HakiosGPU: fill: surface %u is not one 32-bit plane\n", id);
		OSSafeReleaseNULL(s);
		return false;
	}
	ibBytes = round_page_64((uint64_t)s->height * (s->width + 3) * 4);
	ib = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, (vm_size_t) ibBytes, PAGE_SIZE);
	if (ib == NULL) {
		OSSafeReleaseNULL(s);
		return false;
	}
	IOLockLock(gGPULock);
	{
		IOByteCount first = 0;
		uint64_t at = s->memory->getPhysicalSegment(0, &first, kIOMemoryMapperNone);

		vayu_crumb("gpu fill: surface %u, %#llx bytes from %#llx (%#llx in one piece): mapped for the GPU\n", id, size,
		    at, (uint64_t)first);
	}
	surfaceAt = fillMap(s->memory, size);
	ibAt = surfaceAt != 0 ? fillMap(ib, ibBytes) : 0;
	vayu_crumb("gpu fill: surface at GPU %#llx, commands at %#llx\n", surfaceAt, ibAt);
	if (ibAt != 0) {
		uint32_t at = 0, start = 0;

		w = (uint32_t *) ib->getBytesNoCopy();
		for (uint32_t y = 0; y < s->height && count < FILL_IBS_MAX; y++) {
			uint64_t row = surfaceAt + (uint64_t)y * s->bytesPerRow;
			uint32_t n = s->width + 2;
			uint32_t r = s->height > 1 ? y * 255 / (s->height - 1) : 0;

			if (at - start + n + 1 > FILL_IB_WORDS_MAX) {   /* this indirect buffer is full: the next one */
				addresses[count] = ibAt + 4ull * start;
				words[count++] = at - start;
				start = at;
			}
			w[at++] = 7u << 28 | n | fillParity(n) << 15 | FILL_CP_MEM_WRITE << 16 | fillParity(FILL_CP_MEM_WRITE) << 23;
			w[at++] = (uint32_t) row;
			w[at++] = (uint32_t)(row >> 32);
			for (uint32_t x = 0; x < s->width; x++) {
				uint32_t g = s->width > 1 ? x * 255 / (s->width - 1) : 0;

				w[at++] = 0xff000000u | r << 16 | g << 8 | 0x80u;
			}
		}
		if (count < FILL_IBS_MAX && at > start) {
			addresses[count] = ibAt + 4ull * start;
			words[count++] = at - start;
		}
		hakios_gpu_for_device(w, ibBytes);                     /* the commands out to memory */
		hakios_gpu_for_device((void *) px, size);              /* (and nothing of the CPU's left in the surface) */
		vayu_crumb("gpu fill: %u indirect buffers submitted\n", count);
		fence = count != 0 ? hakios_gpu_submit(addresses, words, count) : 0;
		if (fence != 0) {
			__atomic_store_n(&s->gpuFence, fence, __ATOMIC_RELEASE);
			gpuStampNoteFenceLocked(fence);
		}
	}
	IOLockUnlock(gGPULock);
	vayu_crumb("gpu fill: fence %u: waited for\n", fence);
	ok = fence != 0 && gpuWaitFree(fence, 2000);
	vayu_crumb("gpu fill: fence %u %s; unmapped next\n", fence, ok ? "done" : "NOT done");
	IOLog("HakiosGPU: fill: surface %u %ux%u (%llu bytes at GPU %#llx) from %u indirect buffer(s) at %#llx: fence %u %s\n",
	    id, s->width, s->height, size, surfaceAt, count, ibAt, fence, ok ? "done" : "NOT done");
	IOLockLock(gGPULock);
	if (ok || fence == 0) {                 /* (a GPU not done may still read or write there: left to it) */
		if (ibAt != 0) {
			hakios_gpu_unmap(ibAt, ibBytes);
			hakios_gpu_address_free(ibAt, ibBytes);
		}
		if (surfaceAt != 0) {
			hakios_gpu_unmap(surfaceAt, size);
			hakios_gpu_address_free(surfaceAt, size);
		}
		ib->release();
	}
	IOLockUnlock(gGPULock);
	vayu_crumb("gpu fill: done\n");
	*fenceOut = fence;
	OSSafeReleaseNULL(s);
	return ok;
}

/* The run is ending (hakios.adreno.c): nobody is in the middle of anything when the GPU goes. */
void
HakiosGPUStop(void)
{
	IOLockLock(gGPULock);
	hakios_gpu_stop();
	IOLockUnlock(gGPULock);
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

struct gpu_buffer {
	IOMemoryDescriptor *            memory;         /* NULL: this handle is free */
	uint8_t *                       kernel;         /* where it is in the kernel */
	SweetSurface *                  surface;        /* whose memory it is, when not its own (held) */
	uint64_t                        address;        /* the GPU's for it */
	uint64_t                        size;
	uint32_t                        flags;
	uint32_t                        seed;           /* the surface's when it was last pushed out of the cache, */
	uint64_t                        pushed;         /* ... and when that was */
	bool                            seen;           /* by the program: mapped, and from then on written by it */
	uint32_t                        fence;          /* the last submission that names it (0: none has) */
	vayu_gpu_fair_flush             flush;          /* vayu_gpu_sel_flush: pushed out of the cache since it was imported */
};

/*
 * Is the GPU only reading this buffer -- the program's own flag for it (msm_gem_new's MSM_BO_GPU_READONLY), or a
 * submission that names it for reading and not for writing? Only what says so out loud counts: a submission that
 * names a buffer with neither flag may be written by it (freedreno names every buffer of a frame alike), and keeps
 * the push it always had.
 */
static bool
gpuReadOnly(const struct gpu_buffer * b, uint32_t flags)
{
	if ((b->flags & MSM_BO_GPU_READONLY) != 0) {
		return true;
	}
	return (flags & (MSM_SUBMIT_BO_READ | MSM_SUBMIT_BO_WRITE)) == MSM_SUBMIT_BO_READ;
}

/*
 * A buffer given back while the GPU is still at it: its memory and its place in the GPU's
 * address space are kept until the submission is done, and nobody waits for that. (A window
 * server that makes a surface for every frame gives the last frame's back while the GPU draws
 * this one: waiting there, for all the GPU had been given, cost it some five milliseconds a
 * frame.)
 */
struct gpu_left {
	IOMemoryDescriptor *            memory;
	SweetSurface *                  surface;
	uint64_t                        address, size;
	uint32_t                        fence, flags;
};
#define GPU_LEFT                64

/*
 * A buffer of the program's own given back, and done with: kept, memory and place in the GPU's
 * address space, for the next one of the same size and kind. CoreAnimation makes a new texture to
 * draw a blur into for every frame of an animation with one (Search: 1082 x 1226, 6 MB with Mesa's
 * rounding), and gives them back only later, a score at a time; Mesa keeps what is given back for
 * a second and then lets it go. Each made afresh here took 2 to 3.5 ms of the window server's frame
 * (memory got, cleared, made write-combined, and entered page by page into the GPU's address
 * space). A buffer kept is given again as it is, not cleared: it was the same program's (Mesa's own
 * cache gives buffers back the same way). At most GPU_KEPT_BYTES are kept (the one kept longest
 * makes way), none for longer than GPU_KEPT_SECONDS. rc.jobs.fps, Search: 8 such textures made
 * slowly instead of 77, the window server's frames drawn in 6.8 ms instead of 9.3-10 (median).
 */
struct gpu_kept {
	IOMemoryDescriptor *            memory;         /* NULL: this place is free */
	uint8_t *                       kernel;
	uint64_t                        address, size, since;
	uint32_t                        flags;
};
#define GPU_KEPT                48
#define GPU_KEPT_BYTES          (160ull << 20)
#define GPU_KEPT_SECONDS        60              /* a buffer not asked for again in so long is let go */
#define GPU_KEPT_SECONDS_PERF27 30              /* vayu_gpu_perf27=1: the window server asks for one again sooner */
#define GPU_KEEP_FROM           (256u << 10)    /* bytes: smaller ones are not worth it */
static TUNABLE(uint32_t, gGPUKeep, "gpu_keep", 1);      /* boot-arg gpu_keep=0 (a test): none kept; gpu_keep=2: kept ones cleared when given again */

/* vayu_gpu_perf27=1 (file's top): a kept one is given up sooner, and each is a eighth of the pool, not a quarter. */
static uint32_t
gpuKeptSeconds(void)
{
	return gpuSwitch("vayu_gpu_perf27") ? GPU_KEPT_SECONDS_PERF27 : GPU_KEPT_SECONDS;
}

static uint64_t
gpuKeptPiece(void)
{
	return gpuSwitch("vayu_gpu_perf27") ? (GPU_KEPT_BYTES >> 3) : (GPU_KEPT_BYTES >> 2);
}

class HakiosGPUUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(HakiosGPUUserClient);

	task_t                  fTask;
	struct gpu_buffer *     fBuffers;               /* handle n is fBuffers[n - 1] */
	uint32_t                fNextQueue;
	uint32_t                fNextBuffer;            /* where the search for a free handle starts: one given back is not the next given */
	uint32_t                fBufferCount;
	uint64_t                fBufferBytes;
	uint32_t                fSubmits;
	uint32_t                fStrangers;             /* requests that named a buffer the client does not have */
	struct gpu_left         fLeft[GPU_LEFT];
	uint32_t                fLeftCount;
	struct gpu_kept         fKept[GPU_KEPT];
	uint64_t                fKeptBytes;
	vayu_gpu_fair_client    fFair;                  /* vayu_gpu_fair_ms: whose program this is, and its last fence */

	struct gpu_buffer * buffer(uint32_t handle);
	struct gpu_buffer * newBuffer(IOMemoryDescriptor * memory, uint64_t from, uint64_t size, uint32_t flags, uint32_t * handle);
	void freeBuffer(struct gpu_buffer * b);
	bool keep(IOMemoryDescriptor * memory, uint8_t * kernel, uint64_t address, uint64_t size, uint32_t flags);
	void dropKept(struct gpu_kept * k);
	void reap(void);
	IOReturn gemNew(struct msm_gem_new * request);
	IOReturn surfaceBuffer(struct hakios_surface * request);
	IOReturn gemInfo(struct msm_gem_info * request);
	IOReturn submit(struct msm_gem_submit * request);
	IOReturn show(const struct hakios_show * request);

public:
	virtual bool initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties) APPLE_KEXT_OVERRIDE;
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosGPUUserClient, IOUserClient);

bool
HakiosGPUUserClient::initWithTask(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
		return false;
	}
	fTask = owningTask;
	return true;
}

bool
HakiosGPUUserClient::start(IOService * provider)
{
	if (!hakios_gpu_ready() || !IOUserClient::start(provider)) {
		return false;
	}
	fBuffers = IONewZero(struct gpu_buffer, GPU_BUFFERS);
	if (fBuffers != NULL && gGPUFairOn) {
		/* (which process this is: the window server is the one whose submissions are never held back) */
		char name[VAYU_GPU_FAIR_NAME_MAX];

		name[0] = 0;
		proc_selfname(name, (int) sizeof(name));
		vayu_gpu_fair_client_init(&fFair, name);
	}
	if (gpuTrace() && fBuffers != NULL) {
		/* the step the iOS 27 logs of f12-04 stop at: no HakiosGPU client of backboardd's ever appears in them */
		IOLog("HakiosGPU: a client of the GPU: pid %d (the window server reaches here before its first submission)\n",
		    proc_selfpid());
	}
	return fBuffers != NULL;
}

/*
 * With the lock held, and the GPU done with everything it has been given (`idle`). If it is
 * not -- it has stopped answering -- the buffer's memory stays the GPU's for good: it may yet be
 * written, and must not be somebody else's by then.
 */
void
HakiosGPUUserClient::freeBuffer(struct gpu_buffer * b)
{
	bool busy = hakios_gpu_ready() && b->fence != 0 && !hakios_gpu_done(b->fence);

	/*
	 * vayu_gpu_perf27=1 (file's top): the queue is trimmed before it is waited in. A window server that makes a
	 * surface for every frame fills all GPU_LEFT places within a frame's worth of submissions, and the wait below is
	 * then a second of its frame -- so what the GPU is done with goes first (the entries the whole queue has), and
	 * only a queue with nothing done in it is waited for, as before.
	 */
	if (busy && fLeftCount == GPU_LEFT && gpuSwitch("vayu_gpu_perf27")) {
		reap();
		busy = hakios_gpu_ready() && b->fence != 0 && !hakios_gpu_done(b->fence);
	}
	if (busy && fLeftCount == GPU_LEFT) {
		busy = !gpuWait(b->fence, 1000);        /* (nowhere to keep it: this one is waited for) */
	}
	if (busy && fLeftCount < GPU_LEFT) {
		struct gpu_left * left = &fLeft[fLeftCount++];

		left->memory = b->memory;
		left->surface = b->surface;
		left->address = b->address;
		left->size = b->size;
		left->fence = b->fence;
		left->flags = b->flags;
	} else {
		if (busy) {
			static uint32_t said;

			b->memory->retain();
			if (said++ < 8) {
				IOLog("HakiosGPU: the GPU is not done with what it was given: a buffer of %llu bytes stays its own\n", b->size);
			}
		} else if (b->surface == NULL && hakios_gpu_ready() && keep(b->memory, b->kernel, b->address, b->size, b->flags)) {
			b->memory = NULL;               /* (now the kept one's) */
		} else if (hakios_gpu_ready()) {
			hakios_gpu_unmap(b->address, b->size);
			hakios_gpu_address_free(b->address, b->size);
		}
		if (b->memory != NULL) {
			b->memory->release();
		}
		OSSafeReleaseNULL(b->surface);
	}
	b->memory = NULL;
	b->surface = NULL;
	fBufferCount--;
	fBufferBytes -= b->size;
}

/* The buffers that were given back early and that the GPU is done with now: freed. With the lock held. */
void
HakiosGPUUserClient::reap(void)
{
	for (uint32_t i = 0; i < fLeftCount;) {
		struct gpu_left * left = &fLeft[i];

		if (hakios_gpu_ready() && !hakios_gpu_done(left->fence)) {
			i++;
			continue;
		}
		if (left->surface == NULL && hakios_gpu_ready() &&
		    keep(left->memory, NULL, left->address, left->size, left->flags)) {
			left->memory = NULL;
		} else if (hakios_gpu_ready()) {
			hakios_gpu_unmap(left->address, left->size);
			hakios_gpu_address_free(left->address, left->size);
		}
		if (left->memory != NULL) {
			left->memory->release();
		}
		OSSafeReleaseNULL(left->surface);
		*left = fLeft[--fLeftCount];
	}
}

IOReturn
HakiosGPUUserClient::clientClose(void)
{
	if (gpuTrace()) {
		IOLog("HakiosGPU: the client of pid %d is gone (buffers %u, submissions %u)\n", proc_selfpid(), fBufferCount,
		    fSubmits);
	}
	if (fBuffers != NULL) {
		IOLockLock(gGPULock);
		/* what the client had the GPU do last may still be going on, in these buffers */
		if (hakios_gpu_ready()) {
			gpuWait(hakios_gpu_last(), 1000);
		}
		for (uint32_t i = 0; i < GPU_BUFFERS; i++) {
			if (fBuffers[i].memory != NULL) {
				freeBuffer(&fBuffers[i]);
			}
		}
		reap();
		for (uint32_t i = 0; i < GPU_KEPT; i++) {
			dropKept(&fKept[i]);
		}
		if (fLeftCount != 0) {
			IOLog("HakiosGPU: the GPU is not done with %u buffers of a program that is gone: they stay its own\n", fLeftCount);
		}
		IOLockUnlock(gGPULock);
	}
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

void
HakiosGPUUserClient::free(void)
{
	if (fBuffers != NULL) {
		IODelete(fBuffers, struct gpu_buffer, GPU_BUFFERS);
		fBuffers = NULL;
	}
	IOUserClient::free();
}

struct gpu_buffer *
HakiosGPUUserClient::buffer(uint32_t handle)
{
	if (handle == 0 || handle > GPU_BUFFERS || fBuffers[handle - 1].memory == NULL) {
		/* (a program that names a buffer it has given back draws into somebody else's next: worth knowing) */
		if (handle != 0 && fStrangers++ < 16) {
			IOLog("HakiosGPU: buffer %u is asked for and is not there\n", handle);
		}
		return NULL;
	}
	return &fBuffers[handle - 1];
}

/*
 * A handle and addresses of the GPU's for `size` bytes of a memory descriptor, from byte `from`
 * of it on (wired memory; both in whole pages). With the lock held; NULL: there is no room.
 */
struct gpu_buffer *
HakiosGPUUserClient::newBuffer(IOMemoryDescriptor * memory, uint64_t from, uint64_t size, uint32_t flags, uint32_t * handle)
{
	struct gpu_buffer * b = NULL;
	bool mapped;

	for (uint32_t n = 0; n < GPU_BUFFERS; n++) {
		uint32_t i = (fNextBuffer + n) % GPU_BUFFERS;

		if (fBuffers[i].memory == NULL) {
			b = &fBuffers[i];
			*handle = i + 1;
			fNextBuffer = i + 1;
			break;
		}
	}
	if (b == NULL || (b->address = hakios_gpu_address(size)) == 0) {
		IOLog("HakiosGPU: no %s left for a buffer of %llu bytes\n", b ? "addresses" : "handles", size);
		return NULL;
	}
	mapped = mapPages(memory, from, b->address, size, (flags & MSM_BO_GPU_READONLY) != 0);
	hakios_gpu_mapped();
	if (!mapped) {
		hakios_gpu_unmap(b->address, size);
		hakios_gpu_address_free(b->address, size);
		IOLog("HakiosGPU: a buffer of %llu bytes cannot be entered into the GPU's address space\n", size);
		return NULL;
	}
	b->size = size;
	b->flags = flags;
	b->seed = 0;
	b->pushed = 0;
	b->seen = false;
	b->fence = 0;
	vayu_gpu_fair_flush_reset(&b->flush);
	b->surface = NULL;
	fBufferCount++;
	fBufferBytes += size;
	return b;
}

/* With the lock held. */
void
HakiosGPUUserClient::dropKept(struct gpu_kept * k)
{
	if (k->memory == NULL) {
		return;
	}
	if (hakios_gpu_ready()) {
		hakios_gpu_unmap(k->address, k->size);
		hakios_gpu_address_free(k->address, k->size);
	}
	k->memory->release();
	k->memory = NULL;
	fKeptBytes -= k->size;
}

/* With the lock held, the GPU done with the buffer: kept if it is worth it (those kept longest make way). */
bool
HakiosGPUUserClient::keep(IOMemoryDescriptor * memory, uint8_t * kernel, uint64_t address, uint64_t size, uint32_t flags)
{
	struct gpu_kept * place = NULL;

	/* vayu_gpu_perf27=1 (file's top): a eighth of the pool a piece, not a quarter (the trim kept of 60-80 FPS) */
	if (gGPUKeep == 0 || size < GPU_KEEP_FROM || size > gpuKeptPiece() || memory == NULL ||
	    (kernel == NULL && OSDynamicCast(IOBufferMemoryDescriptor, memory) == NULL)) {
		return false;
	}
	for (;;) {
		struct gpu_kept * oldest = NULL;

		place = NULL;
		for (uint32_t i = 0; i < GPU_KEPT; i++) {
			if (fKept[i].memory == NULL) {
				place = place != NULL ? place : &fKept[i];
			} else if (oldest == NULL || fKept[i].since < oldest->since) {
				oldest = &fKept[i];
			}
		}
		if (place != NULL && fKeptBytes + size <= GPU_KEPT_BYTES) {
			break;
		}
		dropKept(oldest);
	}
	place->memory = memory;
	place->kernel = kernel != NULL ? kernel : (uint8_t *) OSDynamicCast(IOBufferMemoryDescriptor, memory)->getBytesNoCopy();
	place->address = address;
	place->size = size;
	place->flags = flags;
	place->since = mach_absolute_time();
	fKeptBytes += size;
	return true;
}

IOReturn
HakiosGPUUserClient::gemNew(struct msm_gem_new * request)
{
	uint64_t size = round_page_64(request->size), began = mach_absolute_time();
	struct gpu_buffer * b;
	IOBufferMemoryDescriptor * memory;

	if (size == 0 || size > GPU_BUFFER_MAX) {
		return kIOReturnBadArgument;
	}
	/* one kept of this size and kind, if there is one (the one kept last: likeliest still in the caches' way) */
	IOLockLock(gGPULock);
	struct gpu_kept * found = NULL;
	uint64_t old;

	nanoseconds_to_absolutetime((uint64_t) gpuKeptSeconds() * NSEC_PER_SEC, &old);
	for (uint32_t i = 0; i < GPU_KEPT; i++) {
		struct gpu_kept * k = &fKept[i];

		if (k->memory != NULL && began - k->since > old) {
			dropKept(k);
		}

		if (k->memory != NULL && k->size == size && k->flags == request->flags && (found == NULL || k->since > found->since)) {
			found = k;
		}
	}
	for (uint32_t n = 0; found != NULL && n < GPU_BUFFERS; n++) {
		uint32_t h = (fNextBuffer + n) % GPU_BUFFERS;

		if (fBuffers[h].memory == NULL) {
			b = &fBuffers[h];
			bzero(b, sizeof(*b));
			b->memory = found->memory;
			b->kernel = found->kernel;
			b->address = found->address;
			b->size = found->size;
			b->flags = found->flags;
			fNextBuffer = h + 1;
			fBufferCount++;
			fBufferBytes += size;
			request->handle = h + 1;
			found->memory = NULL;
			fKeptBytes -= size;
			gGPUStat.given_again++;
			IOLockUnlock(gGPULock);
			if (gGPUKeep == 2) {
				bzero(b->kernel, (size_t) b->size);
				hakios_gpu_to_memory(b->kernel, b->size);
			}
			return kIOReturnSuccess;
		}
	}
	IOLockUnlock(gGPULock);
	/* (the memory comes zeroed, and making it write-combined pushes the zeroes out of the cache) */
	memory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared |
	    (gGPUCached ? 0 : kIOMapWriteCombineCache), (vm_size_t) size, PAGE_SIZE);
	if (memory == NULL) {
		IOLog("HakiosGPU: no memory for a buffer of %llu bytes (%u buffers, %llu MB with this client)\n", size, fBufferCount,
		    fBufferBytes >> 20);
		return kIOReturnNoMemory;
	}
	/*
	 * (SPEC-A-K8, after macOS-uke 0008: a new write-combined buffer is not trusted to be out of the cache -- its pages
	 * have a write-back alias in the physical aperture on this kernel): cleaned and invalidated, before the client
	 * has it, whatever its caching.
	 */
	hakios_gpu_to_memory(memory->getBytesNoCopy(), size);

	IOLockLock(gGPULock);
	b = newBuffer(memory, 0, size, request->flags, &request->handle);
	if (b != NULL) {
		b->memory = memory;
		b->kernel = (uint8_t *) memory->getBytesNoCopy();
		gGPUStat.made++;
		gGPUStat.making += mach_absolute_time() - began;
	}
	IOLockUnlock(gGPULock);
	if (b == NULL) {
		memory->release();
		return kIOReturnNoMemory;
	}
	return kIOReturnSuccess;
}

/*
 * The memory of an IOSurface as a buffer: its pixels, from the page after the surface's shared
 * state on (MiniIOSurface.h) -- or, for a surface whose pixels are a scanout frame (boot-arg
 * fb_zero=1), from the frame itself. The surface is held for as long as the buffer is there. A
 * surface that is a buffer of this client's already is that buffer again, as with Linux's handles:
 * so the client must not be giving that buffer back at the same moment (freedreno asks under the
 * lock it gives buffers back under). Asked only to describe (kHakiosDescribe), no buffer is made.
 */
IOReturn
HakiosGPUUserClient::surfaceBuffer(struct hakios_surface * request)
{
	SweetSurface * s = sweet_surface_copy(request->surface);
	struct gpu_buffer * b = NULL;
	uint64_t size, began = mach_absolute_time();
	uintptr_t kernel;

	if (s == NULL) {
		return kIOReturnNotFound;
	}
	if (s->memory == NULL || s->prepared || s->snapTask != NULL) {
		/* (a program's own memory with a surface made around it: its lifetime is the program's, not the GPU's) */
		OSSafeReleaseNULL(s);
		return kIOReturnUnsupported;
	}
	size = round_page_64(s->allocSize);
	kernel = s->kernelAddress();
	if (size == 0 || size > GPU_BUFFER_MAX || size > s->memory->getLength() || kernel == 0) {
		OSSafeReleaseNULL(s);
		return kIOReturnNoMemory;
	}
	request->size = size;
	request->offset = s->offset;
	request->rowBytes = s->bytesPerRow;
	request->width = s->width;
	request->height = s->height;
	request->pixelFormat = s->pixelFormat;
	request->planes = s->planeCount;
	if (request->handle == kHakiosDescribe) {
		request->handle = 0;
		OSSafeReleaseNULL(s);
		return kIOReturnSuccess;
	}

	IOLockLock(gGPULock);
	for (uint32_t i = 0; i < GPU_BUFFERS; i++) {
		if (fBuffers[i].memory != NULL && fBuffers[i].surface == s) {
			b = &fBuffers[i];
			request->handle = i + 1;
			break;
		}
	}
	if (b != NULL) {
		OSSafeReleaseNULL(s);           /* (the buffer holds it already) */
	} else if ((b = newBuffer(s->memory, 0, size, 0, &request->handle)) != NULL) {
		s->memory->retain();
		b->memory = s->memory;
		b->kernel = (uint8_t *) kernel;
		b->surface = s;                 /* (sweet_surface_copy's reference) */
		gGPUStat.surfaces++;
	}
	gGPUStat.taking += mach_absolute_time() - began;
	IOLockUnlock(gGPULock);
	if (b == NULL) {
		OSSafeReleaseNULL(s);
		return kIOReturnNoMemory;
	}
	return kIOReturnSuccess;
}

IOReturn
HakiosGPUUserClient::gemInfo(struct msm_gem_info * request)
{
	struct gpu_buffer * b;
	IOReturn ret = kIOReturnSuccess;

	IOLockLock(gGPULock);
	b = buffer(request->handle);
	if (b == NULL) {
		ret = kIOReturnBadArgument;
	} else if (request->info == MSM_INFO_GET_OFFSET) {
		request->value = (uint64_t) request->handle << 32;      /* nobody maps by it here */
	} else if (request->info == MSM_INFO_GET_IOVA) {
		request->value = b->address;
	} else if (request->info == MSM_INFO_GET_FLAGS) {
		request->value = b->flags;
	} else if (request->info != MSM_INFO_SET_NAME) {            /* a name for somebody's debugger: not kept */
		ret = kIOReturnUnsupported;
	}
	IOLockUnlock(gGPULock);
	return ret;
}

IOReturn
HakiosGPUUserClient::submit(struct msm_gem_submit * request)
{
	struct msm_gem_submit_bo * bos = NULL;
	struct msm_gem_submit_cmd * cmds = NULL;
	uint64_t addresses[GPU_SUBMIT_CMDS];
	uint32_t words[GPU_SUBMIT_CMDS], count = 0;
	uint64_t began, nanos, again;
	IOReturn ret = kIOReturnBadArgument;

	if (request->nr_cmds == 0 || request->nr_cmds > GPU_SUBMIT_CMDS || request->nr_bos == 0 || request->nr_bos > GPU_SUBMIT_BOS) {
		IOLog("HakiosGPU: a submission of %u command buffers in %u buffers: not taken\n", request->nr_cmds, request->nr_bos);
		return kIOReturnBadArgument;
	}
	bos = IONew(struct msm_gem_submit_bo, request->nr_bos);
	cmds = IONew(struct msm_gem_submit_cmd, request->nr_cmds);
	if (bos == NULL || cmds == NULL) {
		ret = kIOReturnNoMemory;
		goto out;
	}
	if (copyin((user_addr_t) request->bos, bos, request->nr_bos * sizeof(*bos)) != 0 ||
	    copyin((user_addr_t) request->cmds, cmds, request->nr_cmds * sizeof(*cmds)) != 0) {
		ret = kIOReturnVMError;
		goto out;
	}
	IOLockLock(gGPULock);
	/*
	 * vayu_gpu_fair_ms=N (vayu_gpu_fair.h): this program's last submission is waited for first, so that the window
	 * server's next frame stands behind one submission of this program's and not behind all of them. The window
	 * server itself is never held back, and with the switch at 0 nobody is.
	 *
	 * The wait is taken with this lock let go of: what it waits for is the GPU's to finish, and this lock is the one
	 * the window server's own submission wants (waiting with it held is the deadlock vayu_gpu_fair.h warns of;
	 * gpuWaitFree() is the wait that holds nothing). N bounds it.
	 */
	if (gGPUFairOn && gGPUFair.fair_ms != 0) {
		uint32_t fairFence = 0, fairMs = vayu_gpu_fair_wait_ms(&gGPUFair, &fFair, &fairFence);

		if (fairMs != 0 && fairFence != 0) {
			uint64_t fairBegan = mach_absolute_time(), fairNs = 0;

			IOLockUnlock(gGPULock);
			(void) gpuWaitFree(fairFence, fairMs);
			IOLockLock(gGPULock);
			absolutetime_to_nanoseconds(mach_absolute_time() - fairBegan, &fairNs);
			vayu_gpu_fair_waited(&gGPUFair, fairNs);
		}
	}
	/*
	 * The GPU reads memory and writes memory. What this processor's cache holds of an IOSurface
	 * (somebody has written it, or has read it, as the display's driver does, and the GPU is to
	 * draw into it again) goes out of the cache now: when the surface is said to have changed
	 * (its seed: who writes one is to lock it, and so does a program that has had the GPU draw
	 * into one: userland/src/eagl.c), and in any case once in a few milliseconds, which is once
	 * a frame and not once a submission: not everybody who draws into a surface says so (an
	 * application drawing a picture that is on the screen meanwhile). A surface this program
	 * has mapped, every time. The buffers made here need none of that, unless they are
	 * ordinary memory (gpu_cached=1).
	 */
	began = mach_absolute_time();
	nanoseconds_to_absolutetime(GPU_PUSH_AGAIN_MS * NSEC_PER_MSEC, &again);
	for (uint32_t i = 0; i < request->nr_bos; i++) {
		struct gpu_buffer * b = buffer(bos[i].handle);

		if (b == NULL) {
			continue;
		}
		if (b->surface == NULL && (!b->seen || !gGPUCached)) {
			continue;
		}
		/*
		 * vayu_gpu_sel_flush=1 (vayu_gpu_fair.h): a surface the GPU only reads is pushed when it is imported and not
		 * again, unless the program has mapped it here (the one way its lines in this cache can differ from its
		 * memory that this side can see). 0 by default, and then this asks nothing and the push below happens for
		 * every buffer named, as it did.
		 */
		if (gGPUFairOn && gGPUFair.sel_flush &&
		    vayu_gpu_fair_skip_flush(&gGPUFair, &b->flush, gpuReadOnly(b, bos[i].flags) ? 1 : 0, b->seen ? 1 : 0,
		    b->size)) {
			continue;
		}
		/* (a surface: every submission -- who else writes it does not always say so; the CPU's lines to memory) */
		hakios_gpu_for_device(b->kernel, b->size);
		gGPUStat.flushed += b->size;
	}
	hakios_gpu_to_memory(NULL, 0);                 /* (and what was written last is in memory: a barrier) */
	gGPUStat.flushing += mach_absolute_time() - began;
	gGPUStat.buffers += request->nr_bos;
	for (uint32_t i = 0; i < request->nr_cmds; i++) {
		struct gpu_buffer * b = cmds[i].submit_idx < request->nr_bos ? buffer(bos[cmds[i].submit_idx].handle) : NULL;

		if (cmds[i].type != MSM_SUBMIT_CMD_BUF) {
			continue;                               /* the other kinds are for a GPU shared between address spaces */
		}
		if (b == NULL || cmds[i].nr_relocs != 0 || (cmds[i].size & 3) || (cmds[i].submit_offset & 3) ||
		    (uint64_t) cmds[i].submit_offset + cmds[i].size > b->size) {
			IOLog("HakiosGPU: command buffer %u of a submission: buffer %u, offset %u, %u bytes, %u relocations: not taken\n",
			    i, cmds[i].submit_idx, cmds[i].submit_offset, cmds[i].size, cmds[i].nr_relocs);
			IOLockUnlock(gGPULock);
			goto out;
		}
		addresses[count] = b->address + cmds[i].submit_offset;
		words[count++] = cmds[i].size / 4;
	}
	request->fence = hakios_gpu_submit(addresses, words, count);
	gpuStampNoteFenceLocked(request->fence);
	if (gpu_log && request->fence != 0) {
		/* "tl: Q FENCE at US: N buffers, B of 4 MB or more, W words of commands": what was given (tl: q: what it took) */
		uint32_t big = 0, all_words = 0;
		uint64_t ns;

		for (uint32_t i = 0; i < request->nr_bos; i++) {
			struct gpu_buffer * b = buffer(bos[i].handle);

			big += b != NULL && b->size >= (4u << 20);
		}
		for (uint32_t i = 0; i < count; i++) {
			all_words += words[i];
		}
		absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
		hakios_tl("tl: Q %u at %llu: %u buffers, %u big, %u words\n", request->fence, ns / 1000, request->nr_bos, big, all_words);
	}
	if (request->flags & MSM_SUBMIT_FENCE_FD_OUT) {
		request->fence_fd = -1;
	}
	/*
	 * The surfaces named are being drawn into, or read, until this submission is done: the
	 * display's driver waits for that before it puts one on the panel (MiniIOSurfaceDrawn()).
	 * (freedreno names every buffer for reading and writing alike, so which it is cannot be
	 * told; the last submission of a frame names the surface the frame is drawn into.)
	 * The fence is stored with release: the display's driver reads it, waits for that fence, and
	 * then reads the pixels the core wrote under it -- which is where frames came out half drawn
	 * when the last submission of a frame named another surface than the frame's
	 * (MiniIOSurfaceFenceNow() and MiniIOSurfaceRedrawn() are what tell of that).
	 */
	for (uint32_t i = 0; request->fence != 0 && i < request->nr_bos; i++) {
		struct gpu_buffer * b = buffer(bos[i].handle);

		if (b != NULL) {
			b->fence = request->fence;
			if (b->surface != NULL) {
				__atomic_store_n(&b->surface->gpuFence, request->fence, __ATOMIC_RELEASE);
			}
		}
	}
	reap();
	if (request->fence == 0 && !gGPUReported) {
		gGPUReported = true;
		hakios_gpu_report("the ring is full");
	}
	if (fSubmits++ < 4) {
		IOLog("HakiosGPU: submission %u: %u command buffers, the first at %#llx, %u words\n", request->fence, count,
		    addresses[0], words[0]);
	}
	if (gGPUFairOn) {
		uint64_t fairUs = 0;

		absolutetime_to_nanoseconds(mach_absolute_time() - began, &fairUs);
		vayu_gpu_fair_submitted(&gGPUFair, &fFair, request->fence, (uint32_t) (fairUs / NSEC_PER_USEC));
	}
	/* every five seconds in which something was submitted: how much, and what it cost here */
	gGPUStat.submissions++;
	gGPUStat.commands += count;
	if (gGPUStat.since == 0) {
		gGPUStat.since = began;
	}
	absolutetime_to_nanoseconds(mach_absolute_time() - gGPUStat.since, &nanos);
	if (nanos >= 5 * NSEC_PER_SEC) {
		uint64_t flushing, waiting, taking, worked;
		uint32_t timed, by[7];

		absolutetime_to_nanoseconds(gGPUStat.flushing, &flushing);
		absolutetime_to_nanoseconds(gGPUStat.waiting, &waiting);
		absolutetime_to_nanoseconds(gGPUStat.taking, &taking);
		hakios_gpu_worked(&worked, &timed, by);
		uint64_t making;

		absolutetime_to_nanoseconds(gGPUStat.making, &making);
		IOLog("HakiosGPU: buffers: %u made in %llu us each, %u kept ones given again (%llu MB kept)\n", gGPUStat.made,
		    gGPUStat.made ? making / NSEC_PER_USEC / gGPUStat.made : 0, gGPUStat.given_again, fKeptBytes >> 20);
		IOLog("HakiosGPU: %u submissions in %llu ms: %u command buffers and %u buffers named, %llu KB out of the cache "
		    "in %llu us a submission; the GPU worked %llu us on each of %u (%u under 0.1 ms, %u under 0.25, %u under 0.5, "
		    "%u under 1, %u under 2, %u under 4, %u longer; %llu ms in all); %u waits of %llu us, %u over before they "
		    "began; %u IOSurfaces taken as buffers in %llu us each; %u buffers, %llu MB\n",
		    gGPUStat.submissions, nanos / NSEC_PER_MSEC, gGPUStat.commands, gGPUStat.buffers,
		    (gGPUStat.flushed >> 10) / gGPUStat.submissions, flushing / NSEC_PER_USEC / gGPUStat.submissions,
		    timed ? worked / timed : 0, timed, by[0], by[1], by[2], by[3], by[4], by[5], by[6], worked / 1000,
		    gGPUStat.waits, gGPUStat.waits ? waiting / NSEC_PER_USEC / gGPUStat.waits : 0, gGPUStat.over,
		    gGPUStat.surfaces, gGPUStat.surfaces ? taking / NSEC_PER_USEC / gGPUStat.surfaces : 0, fBufferCount,
		    fBufferBytes >> 20);
		if (gGPUFairOn) {
			char fairLine[VAYU_GPU_FAIR_LINE_MAX];

			if (vayu_gpu_fair_log(&gGPUFair, fairLine, sizeof(fairLine))) {
				IOLog("%s", fairLine);
			}
		}
		bzero(&gGPUStat, sizeof(gGPUStat));
	}
	IOLockUnlock(gGPULock);
	ret = request->fence != 0 ? kIOReturnSuccess : kIOReturnTimeout;
out:
	if (bos != NULL) {
		IODelete(bos, struct msm_gem_submit_bo, request->nr_bos);
	}
	if (cmds != NULL) {
		IODelete(cmds, struct msm_gem_submit_cmd, request->nr_cmds);
	}
	return ret;
}

/* Pixels of the caller's (32 bits each, blue first) copied to the panel: for a test to show what it has drawn. */
IOReturn
HakiosGPUUserClient::show(const struct hakios_show * request)
{
	uint64_t size = (uint64_t) request->rowBytes * request->height;
	uint8_t * pixels;
	IOReturn ret = kIOReturnSuccess;

	if (request->width == 0 || request->width > 4096 || request->height == 0 || request->height > 4096 ||
	    request->rowBytes < 4 * request->width) {
		return kIOReturnBadArgument;
	}
	pixels = (uint8_t *) IOMallocData(size);
	if (pixels == NULL) {
		return kIOReturnNoMemory;
	}
	if (copyin((user_addr_t) request->pixels, pixels, size) != 0) {
		ret = kIOReturnVMError;
	} else {
		sweet_fb_vayu_show(pixels, request->width, request->height, request->rowBytes);
	}
	IOFreeData(pixels, size);
	return ret;
}

IOReturn
HakiosGPUUserClient::clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory)
{
	struct gpu_buffer * b;
	IOReturn ret = kIOReturnBadArgument;

	IOLockLock(gGPULock);
	b = buffer(type);
	if (b != NULL) {
		b->memory->retain();
		b->seen = true;
		*memory = b->memory;
		*options = 0;
		ret = kIOReturnSuccess;
	}
	IOLockUnlock(gGPULock);
	return ret;
}

/* the length a request's structure may have: its oldest form .. its current one (msm_drm.h, drm.h, ours) */
static bool
requestLengths(uint32_t selector, size_t * least, size_t * most)
{
	switch (selector) {
	case kMsmGetParam:
	case kMsmSetParam:
		*least = offsetof(struct msm_param, len);       /* (len and pad came with 5.x's SET_PARAM strings) */
		*most = sizeof(struct msm_param);
		return true;
	case kMsmGemNew:
		*least = *most = sizeof(struct msm_gem_new);
		return true;
	case kMsmGemInfo:
		*least = offsetof(struct msm_gem_info, len);
		*most = sizeof(struct msm_gem_info);
		return true;
	case kMsmGemCpuPrep:
		*least = *most = sizeof(struct msm_gem_cpu_prep);
		return true;
	case kMsmGemCpuFini:                            /* struct msm_gem_cpu_fini { u32 handle; } */
	case kMsmSubmitQueueClose:                      /* a u32 id */
		*least = 4;
		*most = 8;
		return true;
	case kMsmGemSubmit:
		*least = offsetof(struct msm_gem_submit, in_syncobjs);  /* (the syncobjs came with 5.8) */
		*most = sizeof(struct msm_gem_submit);
		return true;
	case kMsmWaitFence:
		*least = offsetof(struct msm_wait_fence, queueid);
		*most = sizeof(struct msm_wait_fence);
		return true;
	case kMsmGemMadvise:
		*least = *most = sizeof(struct msm_gem_madvise);
		return true;
	case kMsmSubmitQueueNew:
		*least = *most = sizeof(struct msm_submitqueue);
		return true;
	case kMsmSubmitQueueQuery:
		*least = *most = sizeof(struct msm_submitqueue_query);
		return true;
	case kDrmGemClose:
		*least = *most = sizeof(struct drm_gem_close);
		return true;
	case kHakiosSurface:
		*least = *most = sizeof(struct hakios_surface);
		return true;
	case kHakiosShow:
		*least = *most = sizeof(struct hakios_show);
		return true;
	default:
		return false;
	}
}

IOReturn
HakiosGPUUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	union {
		struct msm_param param;
		struct msm_gem_new gemNew;
		struct msm_gem_info gemInfo;
		struct msm_gem_cpu_prep cpuPrep;
		struct msm_gem_submit submit;
		struct msm_wait_fence waitFence;
		struct msm_gem_madvise madvise;
		struct msm_submitqueue queue;
		struct msm_submitqueue_query query;
		struct drm_gem_close close;
		struct hakios_surface surface;
		struct hakios_show show;
	} r;
	size_t size = args->structureInputSize;
	struct gpu_buffer * b;
	IOReturn ret = kIOReturnSuccess;
	uint64_t zero = 0, patience, waitBegan;
	uint32_t fence;
	bool done = false;                              /* (kMsmWaitFence: the submission is done, the events go after the lock) */

	if (args->structureInput == NULL || size > sizeof(r) || fBuffers == NULL) {
		return kIOReturnBadArgument;
	}
	/*
	 * Each request's own length: from its oldest form libdrm sends (msm_drm.h grew some at the end; the rest is zero, as
	 * Linux's drm_ioctl() fills it) to its current one. A length outside that is refused, and so is a selector that is
	 * not one of these. (The 8796 line took any length up to the union's and zero-filled the rest.)
	 */
	{
		size_t least = 0, most = 0;

		if (!requestLengths(selector, &least, &most)) {
			IOLog("HakiosGPU: request %#x (%zu bytes) is not known here\n", selector, size);
			return kIOReturnUnsupported;
		}
		if (size < least || size > most) {
			static uint32_t said;

			if (said++ < 16) {
				IOLog("HakiosGPU: request %#x of %zu bytes refused (%zu..%zu)\n", selector, size, least, most);
			}
			return kIOReturnBadArgument;
		}
	}
	if (!hakios_gpu_ready() && selector != kHakiosShow) {
		return kIOReturnNotReady;                       /* given back: the run is ending */
	}
	bzero(&r, sizeof(r));
	memcpy(&r, args->structureInput, size);

	switch (selector) {
	case kMsmGetParam:
		ret = hakios_gpu_parameter(r.param.param, &r.param.value) ? kIOReturnSuccess : kIOReturnBadArgument;
		break;
	case kMsmSetParam:                              /* the program's name, for Linux's lists of who uses the GPU */
	case kMsmGemCpuFini:
	case kMsmSubmitQueueClose:
		break;
	case kMsmGemNew:
		ret = gemNew(&r.gemNew);
		break;
	case kMsmGemInfo:
		ret = gemInfo(&r.gemInfo);
		break;
	case kMsmGemCpuPrep:                            /* is the GPU done with a buffer */
		waitBegan = mach_absolute_time();
		IOLockLock(gGPULock);
		patience = (r.cpuPrep.op & MSM_PREP_NOSYNC) ? 0 : millisecondsUntil(&r.cpuPrep.timeout);
		/*
		 * vayu_gpu_irq=1: the wait is for this buffer's own submission -- the fence the last submission that named it
		 * left in it --, as Linux's msm waits per object: a texture is the CPU's again when what draws into it is
		 * done, not when everything queued after it is. A buffer no submission has named is done. Without the
		 * argument the newest submission is waited for, as before.
		 */
		b = buffer(r.cpuPrep.handle);
		fence = vayu_gpu_irq_on() && b != NULL ? b->fence : hakios_gpu_last();
		if (fence != 0 && !gpuWait(fence, patience)) {
			ret = kIOReturnBusy;
			if (patience == 0 && !(r.cpuPrep.op & MSM_PREP_NOSYNC)) {
				waitOver(&r.cpuPrep.timeout, fence);
			}
		}
		IOLockUnlock(gGPULock);
		slowWait("cpu-prep", waitBegan);
		break;
	case kMsmGemSubmit:
		ret = submit(&r.submit);
		break;
	case kMsmWaitFence:
		waitBegan = mach_absolute_time();
		IOLockLock(gGPULock);
		patience = millisecondsUntil(&r.waitFence.timeout);
		if (!gpuWait(r.waitFence.fence, patience)) {
			ret = kIOReturnTimeout;
			if (patience == 0) {
				waitOver(&r.waitFence.timeout, r.waitFence.fence);
			}
		} else {
			done = true;
		}
		IOLockUnlock(gGPULock);
		if (done) {
			/*
			 * The submission is done. A shared event a client tied to it (SweetSurface's trap 8) is signalled
			 * here, in the waiter's context and with no lock of this driver held: the interrupt has already
			 * written its value and woken the waits, and the listeners of the event are told from here. Off both
			 * its arguments this does nothing.
			 */
			sweet_event_fence_drain();
		}
		slowWait("fence", waitBegan);
		break;
	case kMsmGemMadvise:
		r.madvise.retained = 1;
		break;
	case kMsmSubmitQueueNew:
		r.queue.id = ++fNextQueue;
		break;
	case kMsmSubmitQueueQuery:                      /* how often the GPU has faulted on this client's commands */
		if (r.query.data != 0 && r.query.len >= sizeof(zero)) {
			copyout(&zero, (user_addr_t) r.query.data, sizeof(zero));
		}
		break;
	case kDrmGemClose:
		IOLockLock(gGPULock);
		b = buffer(r.close.handle);
		if (b == NULL) {
			ret = kIOReturnBadArgument;
		} else {
			freeBuffer(b);
			reap();
		}
		IOLockUnlock(gGPULock);
		break;
	case kHakiosSurface:
		ret = surfaceBuffer(&r.surface);
		break;
	case kHakiosShow:
		ret = show(&r.show);
		break;
	default:
		IOLog("HakiosGPU: request %#x (%zu bytes) is not known here\n", selector, size);
		ret = kIOReturnUnsupported;
		break;
	}
	if (ret == kIOReturnSuccess && args->structureOutput != NULL) {
		if (args->structureOutputSize > size) {
			args->structureOutputSize = (uint32_t) size;
		}
		memcpy(args->structureOutput, &r, args->structureOutputSize);
	}
	return ret;
}
