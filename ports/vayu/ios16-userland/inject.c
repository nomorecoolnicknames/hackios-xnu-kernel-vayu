/*
 * libhakios.dylib: code of ours inside stock iOS programs.
 *
 * launchd starts the jobs named in INJECT (see build.sh / mkjobs.py) with
 * DYLD_INSERT_LIBRARIES pointing here; dyld honours that because the kernel's AMFI stand-in
 * says so. What is done depends on the program:
 *
 *   backboardd   the window server (CoreAnimation in QuartzCore). There is no GPU, so the
 *                render server must use CoreAnimation's own software rasterizer, and we want to
 *                see why a frame is or is not drawn. The C++ objects are reached by replacing
 *                entries of their virtual tables.
 *                It is also where input enters the system: backboardd is the HID event server,
 *                and without Apple's multitouch driver it has no touch screen. We give it one:
 *                a "virtual" HID service that turns the samples of /dev/hakios-touch into the
 *                events that driver would have sent.
 *
 *                And it does not wait five seconds for an ambient light sensor.
 *
 *   containermanagerd (both of them)
 *                They ask the user manager for the "personas" of the user, of which this
 *                system has none, twenty times a second apart before they give up -- and
 *                everything that needs a container (the window server, for one) waits with
 *                them. Told that personas are not supported, they do not ask.
 *
 * Addresses of things inside the dyld shared cache are those of iOS 16.5 (20F66) for iPhone10,3;
 * every one is checked against what is expected to be there before it is touched.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach/mach_time.h>
#include <notify.h>
#include <objc/runtime.h>
#include "t120_scroll.h"
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include "vayu_store_f38_logic.h" /* n03_f38_inject_hdr */
#include <signal.h>
#include <sys/ucontext.h>
#include <unistd.h>

#include "hakios.gl.h"
#include "hakios.input.h"

extern const void *_dyld_get_shared_cache_range(size_t *length);

#define CACHE_BASE 0x180000000UL                /* where the cache was built to be, before the slide */
#define HAKIOS_GL "/redwood/lib/libhakios.gl.dylib"

static uintptr_t slide;

static void
say(const char *format, ...)
{
	char line[256];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = sizeof(line) - 1;
	}
	write(2, line, (size_t)n);
}

/* Replace one entry of a virtual table (unslid address `slot`) that must now hold `expected`. */
static void *
replace_virtual(const char *what, uintptr_t slot, uintptr_t expected, void *replacement)
{
	uintptr_t *entry = (uintptr_t *)(slot + slide);
	vm_address_t page = (vm_address_t)entry & ~(vm_address_t)(vm_page_size - 1);
	kern_return_t kr;
	void *original;

	if (*entry != expected + slide) {
		say("hakios: %s: found %#lx, expected %#lx; left alone\n", what, *entry - slide, expected);
		return NULL;
	}
	/* the tables are in read-only memory shared by every process: get a private writable copy of the page */
	kr = vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr != KERN_SUCCESS) {
		say("hakios: %s: cannot make the table writable (%d)\n", what, kr);
		return NULL;
	}
	original = (void *)*entry;
	*entry = (uintptr_t)replacement;
	vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ);
	return original;
}

/* ---- backboardd: CA::WindowServer ------------------------------------------------------------ */

#define VT_APPLE_CLCD_DISPLAY   0x1d5b44520UL   /* vtable for CA::WindowServer::AppleCLCDDisplay */
#define VT_EAGL_SERVER          0x1d5b45c58UL   /* vtable for CA::WindowServer::EAGLServer */
#define VSLOT(vtable, offset)   ((vtable) + 0x10 + (offset))

#define DISPLAY_FLAGS(display)  (*(uint64_t *)((char *)(display) + 0x9f2))
#define DISPLAY_B233(display)   (*(uint8_t *)((char *)(display) + 0x233))

static int (*orig_is_ready)(void *display);
static int (*orig_ignore_update_p)(void *display, void *update);
static uintptr_t (*orig_begin_update)(void *display, void *update);
static uintptr_t (*orig_finish_update)(void *display, void *update, unsigned flags);
static void *(*orig_renderer)(void *server);
static uintptr_t (*orig_render_update)(void *server, void *update, unsigned *flags);

static unsigned calls_ready, calls_ignore, calls_begin, calls_finish, calls_render;
static int last_ready = -1, last_ignore = -1;

static int
my_is_ready(void *display)
{
	int ready = orig_is_ready(display);

	if (ready != last_ready || calls_ready < 3) {
		say("hakios: is_ready -> %d (call %u, flags %#llx, b233 %#x)\n", ready, calls_ready,
		    (unsigned long long)DISPLAY_FLAGS(display), DISPLAY_B233(display));
		last_ready = ready;
	}
	calls_ready++;
	return ready;
}

static int
my_ignore_update_p(void *display, void *update)
{
	int ignore = orig_ignore_update_p(display, update) & 1;

	if (ignore != last_ignore || calls_ignore < 3) {
		uint64_t *q = (uint64_t *)((char *)display + 0x220);

		say("hakios: ignore_update_p -> %d (call %u, flags %#llx, update flags %#x)\n", ignore, calls_ignore,
		    (unsigned long long)DISPLAY_FLAGS(display), *(uint32_t *)((char *)update + 0xf0));
		say("hakios:   display +0x220: %#llx %#llx %#llx %#llx %#llx %#llx\n", (unsigned long long)q[0],
		    (unsigned long long)q[1], (unsigned long long)q[2], (unsigned long long)q[3], (unsigned long long)q[4],
		    (unsigned long long)q[5]);
		last_ignore = ignore;
	}
	calls_ignore++;
	return ignore;
}

static uintptr_t
my_begin_update(void *display, void *update)
{
	uintptr_t r = orig_begin_update(display, update);

	if (calls_begin++ < 6) {
		say("hakios: begin_update -> %#lx (flags %#llx)\n", r, (unsigned long long)DISPLAY_FLAGS(display));
	}
	return r;
}

static uintptr_t
my_finish_update(void *display, void *update, unsigned flags)
{
	uintptr_t r = orig_finish_update(display, update, flags);

	if (calls_finish++ < 6) {
		say("hakios: finish_update(%#x) -> %#lx\n", flags, r);
	}
	return r;
}

/*
 * Every frame the server asks for its renderer, and while there is none it tries again to make a
 * Metal and then an OpenGL ES context, which costs a lot and cannot succeed here. One try is enough:
 * without a renderer the server draws with CA::WindowServer::Server::sw_renderer().
 */
static void *
my_renderer(void *server)
{
	static int failed, said;
	void *renderer;

	if (failed) {
		return NULL;
	}
	renderer = orig_renderer(server);
	if (renderer == NULL) {
		failed = 1;
		say("hakios: no accelerated renderer; the software one will draw\n");
	} else if (!said) {
		said = 1;
		say("hakios: the server has an accelerated renderer (%p)\n", renderer);
	}
	return renderer;
}

static uintptr_t
my_render_update(void *server, void *update, unsigned *flags)
{
	uintptr_t r = orig_render_update(server, update, flags);

	if (calls_render++ < 6) {
		say("hakios: render_update -> %#lx (flags %#x)\n", r, flags ? *flags : 0);
	}
	return r;
}

/*
 * CoreAnimation draws a layer's pixels with one of ninety "functions" (a fragment shader each: an
 * image as it is, an image through a colour matrix, a blur of so many samples, ...), and asks
 * its renderer which of them it has. Its OpenGL ES renderer has not half of them (the Metal one
 * has all). Which ones are asked for and missing is worth knowing: said once each.
 * (The last of the ninety, "cst", is not asked about: the OpenGL ES renderer draws it with no
 * program at all. The lock screen's wallpaper goes that way; see plain_draw_begin() in eagl.c.)
 */
#define VT_GLES_CONTEXT         0x1d5b3b540UL   /* vtable for CA::OGL::GLESContext */

static int gl_loaded;                           /* CoreAnimation draws with OpenGL ES (opengl_es() below) */
static void (*gl_function_refused)(unsigned function);  /* our OpenGL ES library keeps count (eagl.c, the census) */
static int (*orig_function_supported)(void *context);

/*
 * Boot-arg glyes=N[,N...]: the renderer is made to answer that it has those functions after all.
 * It has no shader for them, so CoreAnimation draws them with no program -- which is the way the
 * functions it never asks about are drawn, and which our OpenGL ES library stands in for
 * (eagl.c, plain_draw_begin()); without this, what needs such a function is not drawn at all.
 * For finding out what a missing function is for: with it the draw is made, its numbers arrive
 * (function_uniform below), and the picture says whether the thing was that function's.
 */
/*
 * Saying yes to a function the renderer has no shader for is not enough and not safe. Told yes for
 * "sb3" (40) -- the four samples of a shadow's blur, which our OpenGL ES library has a stand-in for
 * (eagl.c, blur4_fragment) -- CoreAnimation takes the way of one it has a shader for, finds none,
 * and the window server dies; it came back every half a minute, with SpringBoard after it, and the
 * stand-in was never reached: a function it asks about and is told yes to is not one it draws with
 * no program. What is needed is to hand it a program where it looks for one, which is another
 * entry of the same table. Until then it is told the truth, and what needs that function is not
 * drawn -- the shadow under a card of the switcher of running applications.
 */
/*
 * Where the window server died. Its crash reports never arrive here -- the kernel says "Failed to
 * send exception EXC_CORPSE_NOTIFY" and that is the end of it -- so a SIGSEGV in CoreAnimation has
 * been a silent restart every half a minute with nothing to go on. This turns one into a line: the
 * address it touched and where it was, both as they would be in the shared cache as built, which
 * "ipsw dyld a2s" turns into a name. Then the signal is let through to kill the process as before.
 */
static void
say_the_fault(int signal_number, siginfo_t *info, void *context_in)
{
	ucontext_t *context = context_in;
	uintptr_t pc = 0, lr = 0;

	if (context != NULL && context->uc_mcontext != NULL) {
		pc = (uintptr_t)context->uc_mcontext->__ss.__pc;
		lr = (uintptr_t)context->uc_mcontext->__ss.__lr;
	}
	/*
	 * And who called, by walking the frame pointers: on arm64 each frame holds the previous one
	 * at [fp] and its return address at [fp + 8]. The crash itself is usually in a library
	 * function -- strdup of a null name, say -- and the frame that matters is two or three up.
	 */
	char frames[8 * 20 + 1] = "";
	size_t used = 0;
	uintptr_t fp = context != NULL && context->uc_mcontext != NULL ? (uintptr_t)context->uc_mcontext->__ss.__fp : 0;

	for (unsigned i = 0; i < 8 && fp != 0 && (fp & 7) == 0; i++) {
		uintptr_t next = ((uintptr_t *)fp)[0], ret = ((uintptr_t *)fp)[1];

		if (ret == 0) {
			break;
		}
		used += (size_t)snprintf(frames + used, sizeof(frames) - used, " %#lx", ret - slide);
		fp = next > fp ? next : 0;      /* the chain only ever goes up the stack */
	}
	say("hakios: signal %d at %p, pc %#lx, lr %#lx, called from%s (unslid)\n", signal_number,
	    info != NULL ? info->si_addr : NULL, pc - slide, lr - slide, frames);
	signal(signal_number, SIG_DFL);
	raise(signal_number);
}

static void
watch_for_faults(void)
{
	struct sigaction action;

	memset(&action, 0, sizeof(action));
	action.sa_sigaction = say_the_fault;
	action.sa_flags = SA_SIGINFO | SA_RESETHAND;
	sigaction(SIGSEGV, &action, NULL);
	sigaction(SIGBUS, &action, NULL);
	/* An Objective-C exception that nobody catches ends in abort(), not in a fault, and a program
	   that dies that way says nothing at all here -- a run that restarted a daemon 31 times was
	   silent until these three were watched as well. */
	sigaction(SIGABRT, &action, NULL);
	sigaction(SIGILL, &action, NULL);
	sigaction(SIGTRAP, &action, NULL);
}

/*
 * CoreAnimation's OpenGL ES renderer keeps the source of one fragment shader per function in a
 * table of its own -- unslid 0x1d5b54790, indexed by the function's number -- and the functions it
 * has no shader for are null entries there. That is the whole of "the renderer has no function
 * 40": GLContext::create_shader takes the source from that table, and function_supported answers
 * from the same place. Made to answer yes without the entry, create_shader hands the null to
 * strdup and the window server dies in strlen, which is what glyes=40 did for a whole afternoon.
 *
 * So the way to give the renderer a function is to give it a source. "sb3" (40) is the single
 * pass of a blur -- GaussianBlurFilter::render -> Context::blur_surface ->
 * BlurState::single_pass_blur -- the one that lays the shadow under a card of the switcher of
 * running applications. It is given the same four places as "ds4" (26) and has no weights of its
 * own, so this is ds4's own shader with the weights taken out, in the dialect the others are
 * written in (sampler2DRect, varying, gl_FragData -- the preamble is added by the renderer).
 *
 * Where this stands. With the entry filled the window server no longer dies: thirty-odd crashes a
 * run become none, with glyes=40 as well, and the function really is drawn -- the renderer rewrites
 * our source into its own dialect (sampler2DRect becomes sampler2D) and compiles it, and the
 * picture changes by a level or two across the whole screen where before it did not change at all.
 *
 * What it does not do is bring back a shadow, and the reason is that none was missing. This
 * function was taken up because a note here said the shadow under a card of the switcher was not
 * drawn; that note was reasoning from "the function is refused", not an observation. Against the
 * same frame drawn by CoreAnimation's software renderer -- which draws everything correctly, only
 * slowly -- the edge of a card is the same to the level: 18, 17, 17, then the card. There is no
 * soft falloff there in either, so there is nothing of that kind to restore.
 *
 * Its effect is nil for a second reason worth writing down: the four places reach the shader as
 * varyings that a vertex shader computes from "uniform highp vec2 offset[4]", and the two groups
 * of four numbers function_uniform delivers for it are of the order of 5e-19 -- zero, for a
 * blur. CoreAnimation asks for the single-pass blur exactly when the radius is too small to need
 * the multi-pass one, so the four samples coincide and the pass copies what it was given.
 */
#define CA_SHADER_TABLE         0x1d5b54790UL

static const char shadow_blur_source[] =
    "uniform lowp sampler2DRect texture0;\n"
    "varying highp vec2 texcoord0, texcoord1, texcoord2, texcoord3;\n"
    "void main () {\n"
    "  lowp vec4 q0, q1, q2, q3;\n"
    "  q0 = texture2DRect(texture0, texcoord0);\n"
    "  q1 = texture2DRect(texture0, texcoord1);\n"
    "  q2 = texture2DRect(texture0, texcoord2);\n"
    "  q3 = texture2DRect(texture0, texcoord3);\n"
    "  gl_FragData[0] = (q0 + q1 + q2 + q3) * 0.25;\n"
    "}\n";

static void
give_the_renderer_a_shader(unsigned function, const char *source)
{
	uintptr_t *entry = (uintptr_t *)(CA_SHADER_TABLE + slide + 8 * (uintptr_t)function);
	vm_address_t page = (vm_address_t)entry & ~(vm_address_t)(vm_page_size - 1);

	if (*entry != 0) {
		say("hakios: CoreAnimation's function %u has a shader of its own; left alone\n", function);
		return;
	}
	/* the table is read-only memory shared by every process: a private writable copy of the page */
	if (vm_protect(mach_task_self(), page, vm_page_size, FALSE,
	    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		say("hakios: CoreAnimation's function %u: cannot make the table of shaders writable\n", function);
		return;
	}
	*entry = (uintptr_t)source;
	vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ);
	say("hakios: CoreAnimation's function %u (\"sb3\") is given a shader of ours\n", function);
}

static uint8_t say_yes[90];
static int compile_shaders_said;                /* boot-arg glcompile=1: write down every shader source */

static void
functions_said_yes(const char *arguments)
{
	static const char names[] = HAKIOS_CA_FUNCTIONS;
	const char *argument = strstr(arguments, "glno=");

	/* glno=N[,N...]: and the other way about, for seeing what a function of ours stands in for */
	for (argument = argument != NULL ? argument + 5 : NULL; argument != NULL && *argument >= '0' && *argument <= '9';) {
		unsigned function = (unsigned)strtoul(argument, (char **)&argument, 10);

		if (function < 90) {
			say_yes[function] = 0;
			say("hakios: the renderer will not answer that it has CoreAnimation's function %u (\"%.3s\")\n",
			    function, names + 4 * function);
		}
		argument = *argument == ',' ? argument + 1 : NULL;
	}
	argument = strstr(arguments, "glyes=");
	for (argument = argument != NULL ? argument + 6 : NULL; argument != NULL && *argument >= '0' && *argument <= '9';) {
		unsigned function = (unsigned)strtoul(argument, (char **)&argument, 10);

		if (function < 90) {
			say_yes[function] = 1;
			say("hakios: the renderer will answer that it has CoreAnimation's function %u (\"%.3s\")\n",
			    function, names + 4 * function);
		}
		argument = *argument == ',' ? argument + 1 : NULL;
	}
}

/*
 * CA::OGL::Context::compile_shader(const char *) -- slot 0x060 of the same table. The OpenGL ES
 * renderer does not carry its shaders ready-made: it assembles the text of each from a preamble
 * (GLESContext::shader_preamble, slot 0x400) and pieces chosen by what the draw needs, and
 * compiles it here. That makes this the place where it looks for a program, and therefore the
 * place where one can be handed to it for a function it has no pieces for ("sb3", 40: the four
 * samples of a shadow's blur, missing under the cards of the switcher). This writes down what it
 * is asked to compile, so that a run with glyes=40 says whether a source is assembled at all
 * before the window server dies, and what it looks like if so.
 */
static uintptr_t (*orig_compile_shader)(void *context, const char *source);

static uintptr_t
my_compile_shader(void *context, const char *source)
{
	static unsigned told, seen;

	/* that it is called at all is worth one line, because a renderer that compiles nothing here
	   would mean the text is assembled and compiled somewhere this table does not reach */
	if (seen++ == 0) {
		say("hakios: CoreAnimation compiles its shaders through the table (the first of them, %zu characters)\n",
		    source != NULL ? strlen(source) : 0);
	}
	if (compile_shaders_said && told < 24) {
		told++;
		say("hakios: CoreAnimation compiles a shader, %zu characters:\n", source != NULL ? strlen(source) : 0);
		for (size_t at = 0, length = source != NULL ? strlen(source) : 0; at < length; at += 700) {
			say("hakios:  %.700s\n", source + at);
		}
	}
	return orig_compile_shader(context, source);
}

static int
my_function_supported(void *context)
{
	static const char names[] = HAKIOS_CA_FUNCTIONS;
	static uint8_t said[256];
	int supported = orig_function_supported(context);
	uint8_t function = *(*(uint8_t **)((char *)context + 0x10) + 0x10);

	if (!supported && function < 90 && say_yes[function] && gl_loaded) {
		if (!said[function]) {
			said[function] = 1;
			say("hakios: CoreAnimation's function %u (\"%.3s\"): the renderer is made to say it has it\n",
			    function, names + 4 * function);
		}
		return 1;
	}
	if (!supported && gl_function_refused != NULL) {
		gl_function_refused(function);
	}
	if (!supported && !said[function]) {
		said[function] = 1;
		say("hakios: CoreAnimation's OpenGL ES renderer has no function %u (\"%.3s\"): what needs it is not drawn\n",
		    function, function < 90 ? names + 4 * function : "?");
	}
	return supported;
}

/*
 * A function that takes numbers besides its textures (a colour matrix, say) is given them through
 * GLContext::function_uniform(), which hands them to the function's shader. The functions the
 * OpenGL ES renderer has no shader for are drawn all the same, with no program, and their numbers
 * go nowhere. Our OpenGL ES library draws some of those with programs of its own (eagl.c,
 * plain_draw_begin()): it is told the numbers here, and with them the context, in which it
 * finds which function a draw is.
 */
static void (*orig_function_uniform)(void *context, unsigned index, size_t components, size_t count, const float *values);
static void (*gl_function_values)(void *context, unsigned function, unsigned index, size_t components, size_t count,
    const float *values);

static void
my_function_uniform(void *context, unsigned index, size_t components, size_t count, const float *values)
{
	uint8_t function = *(*(uint8_t **)((char *)context + 0x10) + 0x10);

	/*
	 * Who is calling. Told yes for a function it has no shader for (glyes=40), CoreAnimation gets
	 * this far -- it hands the function its numbers -- and then dies in whatever comes next, which
	 * is where it takes the program for the function out of a table of its own. These addresses,
	 * unslid, name that caller for "ipsw dyld a2s", and it is the only thread to pull: nothing is
	 * ever compiled for the function (no shader arrives at our library), and the compiler is not
	 * reached through the renderer's table either.
	 */
	if (say_yes[function < 90 ? function : 0]) {
		static uint8_t told[90];

		if (function < 90 && !told[function]) {
			told[function] = 1;
			say("hakios: function %u takes its numbers from %#lx %#lx %#lx\n", function,
			    (uintptr_t)__builtin_return_address(0) - slide,
			    (uintptr_t)__builtin_return_address(1) - slide,
			    (uintptr_t)__builtin_return_address(2) - slide);
		}
	}
	if (gl_function_values != NULL) {
		gl_function_values(context, function, index, components, count, values);
	}
	orig_function_uniform(context, index, components, count, values);
}

static void
window_server_fixes(void)
{
	orig_is_ready = replace_virtual("is_ready", VSLOT(VT_APPLE_CLCD_DISPLAY, 0xb0), 0x1882f0908UL, my_is_ready);
	orig_ignore_update_p = replace_virtual("ignore_update_p", VSLOT(VT_APPLE_CLCD_DISPLAY, 0x138), 0x1882e0c90UL,
	    my_ignore_update_p);
	orig_begin_update = replace_virtual("begin_update", VSLOT(VT_APPLE_CLCD_DISPLAY, 0x170), 0x1882ddda4UL,
	    my_begin_update);
	orig_finish_update = replace_virtual("finish_update", VSLOT(VT_APPLE_CLCD_DISPLAY, 0x178), 0x1882c8568UL,
	    my_finish_update);
	orig_renderer = replace_virtual("renderer", VSLOT(VT_EAGL_SERVER, 0x1a0), 0x1882e2548UL, my_renderer);
	orig_render_update = replace_virtual("render_update", VSLOT(VT_EAGL_SERVER, 0x178), 0x18835770cUL,
	    my_render_update);
	if (gl_loaded) {
		orig_function_supported = replace_virtual("function_supported", VSLOT(VT_GLES_CONTEXT, 0x378), 0x1884a9308UL,
		    my_function_supported);
		if (gl_function_values != NULL) {
			orig_function_uniform = replace_virtual("function_uniform", VSLOT(VT_GLES_CONTEXT, 0x388), 0x1884a9350UL,
			    my_function_uniform);
		}
		/* always, because the boot-args are read in another place than this and the order of the
		   two is not ours to rely on; the hook writes nothing unless glcompile=1 */
		orig_compile_shader = (uintptr_t (*)(void *, const char *))replace_virtual("compile_shader",
		    VSLOT(VT_GLES_CONTEXT, 0x060), 0x1883fc808UL, my_compile_shader);
		say("hakios: the shader compiler of CoreAnimation is %s\n", orig_compile_shader ? "watched" : "NOT watched");
		watch_for_faults();
		{
			char arguments[4096] = "";
			size_t size = sizeof(arguments) - 1;

			if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0 &&
			    strstr(arguments, "glsb3=1") != NULL) {
				give_the_renderer_a_shader(40, shadow_blur_source);
			}
		}
	}
	say("hakios: window server hooks %s\n", orig_is_ready && orig_ignore_update_p && orig_begin_update &&
	    orig_finish_update && orig_renderer && orig_render_update ? "installed" : "INCOMPLETE");
}

/* ---- backboardd: no ambient light sensor ------------------------------------------------------------ */

/*
 * CoreBrightness (-[BLControl waitForALSArrival], called while the window server starts) waits
 * five seconds for the ambient light sensor to turn up among the HID services. There is none
 * and none will come: do not wait for that.
 *
 * Wait for something else instead, at this convenient point: our own touch screen service.
 * backboardd takes for its touch screen a service that is there when its touch processing
 * starts, a moment later; one that turns up afterwards it does not notice. (For as long as
 * the five seconds were waited here, ours was always in time by accident.)
 */
static dispatch_semaphore_t input_services_made;

static void
wait_for_als_arrival(__unused id self, __unused SEL selector)
{
	if (input_services_made != NULL &&
	    dispatch_semaphore_wait(input_services_made, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) != 0) {
		say("hakios: input: no touch screen service after five seconds; going on without\n");
	}
}

__attribute__((unused)) static void
brightness_fixes(void)
{
	Class cls = objc_getClass("BLControl");
	Method method = cls ? class_getInstanceMethod(cls, sel_registerName("waitForALSArrival")) : NULL;
	IMP original = method ? method_getImplementation(method) : NULL;

	if (original == NULL || (uintptr_t)original != 0x1af043734UL + slide) {
		say("hakios: -[BLControl waitForALSArrival]: found %#lx, not what was expected; left alone\n",
		    original ? (uintptr_t)original - slide : 0);
		return;
	}
	method_setImplementation(method, (IMP)wait_for_als_arrival);
}

/* ---- backboardd: the touch screen and the buttons ---------------------------------------------- */

/* IOKit's HID event system, the part that has no public header on iOS (prototypes checked against 20F66) */
typedef struct __IOHIDEvent *IOHIDEventRef;
typedef struct __IOHIDEventSystemClient *IOHIDEventSystemClientRef;
typedef struct __IOHIDServiceClient *IOHIDServiceClientRef;

/* IOHIDVirtualServiceClientCallbacksV2 */
struct virtual_service_callbacks {
	uint64_t version;               /* 2 */
	void (*notification)(void *target, void *refcon, IOHIDServiceClientRef service, uint32_t type, CFDictionaryRef property);
	Boolean (*setProperty)(void *target, void *refcon, IOHIDServiceClientRef service, CFStringRef key, CFTypeRef value);
	CFTypeRef (*copyProperty)(void *target, void *refcon, IOHIDServiceClientRef service, CFStringRef key);
	IOHIDEventRef (*copyEvent)(void *target, void *refcon, IOHIDServiceClientRef service, uint32_t type, IOHIDEventRef matching, uint32_t options);
	int (*setOutputEvent)(void *target, void *refcon, IOHIDServiceClientRef service, IOHIDEventRef event);
	CFTypeRef (*copyMatchingEvent)(void *target, void *refcon, IOHIDServiceClientRef service, CFDictionaryRef matching);
};

extern IOHIDEventSystemClientRef IOHIDEventSystemClientCreateWithType(CFAllocatorRef allocator, int type, CFDictionaryRef attributes);
extern void IOHIDEventSystemClientScheduleWithDispatchQueue(IOHIDEventSystemClientRef client, dispatch_queue_t queue);
extern IOHIDServiceClientRef IOHIDVirtualServiceClientCreateWithCallbacks(IOHIDEventSystemClientRef client, CFDictionaryRef attributes,
    const struct virtual_service_callbacks *callbacks, void *target, void *refcon);
extern Boolean IOHIDVirtualServiceClientRemove(IOHIDServiceClientRef service);
extern Boolean IOHIDVirtualServiceClientDispatchEvent(IOHIDServiceClientRef service, IOHIDEventRef event);
extern IOHIDEventRef IOHIDEventCreateDigitizerEvent(CFAllocatorRef allocator, uint64_t time, uint32_t transducer, uint32_t index,
    uint32_t identity, uint32_t event_mask, uint32_t button_mask, double x, double y, double z, double tip_pressure,
    double barrel_pressure, double twist, Boolean range, Boolean touch, uint32_t options);
extern IOHIDEventRef IOHIDEventCreateDigitizerFingerEvent(CFAllocatorRef allocator, uint64_t time, uint32_t index, uint32_t identity,
    uint32_t event_mask, double x, double y, double z, double tip_pressure, double twist, Boolean range, Boolean touch,
    uint32_t options);
extern IOHIDEventRef IOHIDEventCreateKeyboardEvent(CFAllocatorRef allocator, uint64_t time, uint32_t usage_page, uint32_t usage,
    Boolean down, uint32_t options);
extern void IOHIDEventAppendEvent(IOHIDEventRef parent, IOHIDEventRef child, uint32_t options);
extern void IOHIDEventSetIntegerValue(IOHIDEventRef event, uint32_t field, CFIndex value);

#define HID_CLIENT_SIMPLE               4       /* a client that only sends */
#define HID_CLIENT_RATE_CONTROLLED      3       /* what IOHIDEventSystemClientCreate() makes */
#define HID_PAGE_DIGITIZER              0x0d
#define HID_USAGE_TOUCH_SCREEN          0x04
#define HID_PAGE_CONSUMER               0x0c
#define HID_USAGE_CONSUMER_CONTROL      0x01
#define HID_USAGE_POWER                 0x30    /* the lock button */
#define HID_USAGE_MENU                  0x40    /* the home button */
#define HID_USAGE_VOLUME_UP             0xe9
#define HID_USAGE_VOLUME_DOWN           0xea
#define DIGITIZER_HAND                  3       /* kIOHIDDigitizerTransducerTypeHand */
#define DIGITIZER_RANGE                 0x1     /* event mask: what has changed */
#define DIGITIZER_TOUCH                 0x2
#define DIGITIZER_POSITION              0x4
#define DIGITIZER_FROM_EDGE_TIP         0x800   /* not a change: this finger came in over an edge of the screen */
#define FIELD_IS_BUILT_IN               0x4
#define FIELD_DIGITIZER_DISPLAY_INTEGRATED 0xb0019

#define MAX_FINGERS     10

/*
 * A finger that lands this close to an edge of the screen (a fraction of the width or the height)
 * is said to have come in over that edge. Apple's touch controller tells that from the shape of
 * the contact and marks the finger's events; UIKit's screen edge recognizers (the swipe up that
 * leaves an application, the swipe back in a navigation stack, the pull down from the top) take
 * no touch that is not so marked, whatever its path. All we have is where the finger landed.
 */
#define EDGE_SIDE       (16.0 / 375)
#define EDGE_TOP        (16.0 / 812)
#define EDGE_BOTTOM     (34.0 / 812)    /* the strip below the applications' content, where the home bar is */

static struct {
	bool touching, edge;
	double x, y;
} fingers[MAX_FINGERS];

static CFNumberRef
number(int value)
{
	return CFNumberCreate(NULL, kCFNumberIntType, &value);
}

/* A service of ours (the callbacks' refcon): what it says of itself, and whether the event server has taken it. */
struct service {
	CFMutableDictionaryRef properties;
	volatile bool opened;
};

/* The properties of a service of ours; the event server asks for them one at a time. */
static CFTypeRef
service_copy_property(__unused void *target, void *refcon, __unused IOHIDServiceClientRef service, CFStringRef key)
{
	static CFMutableSetRef asked;
	CFTypeRef value = CFDictionaryGetValue(((struct service *)refcon)->properties, key);

	if (asked == NULL) {
		asked = CFSetCreateMutable(NULL, 0, &kCFTypeSetCallBacks);
	}
	if (value == NULL && !CFSetContainsValue(asked, key) && CFSetGetCount(asked) < 40) {
		char name[96] = "?";

		CFSetAddValue(asked, key);
		CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8);
		say("hakios: input: the event server asks for property \"%s\", which we do not have\n", name);
	}
	return value ? CFRetain(value) : NULL;
}

/*
 * What the window server last asked of the touch screen ("TouchDetectionMode"), in the low
 * byte: 1 = report touches; TOUCH_MODE_WAKE while the display is off and a tap is to wake it
 * -- which Apple's multitouch controller then does on its own; TOUCH_MODE_OFF = nothing at
 * all. (Seen: 0xff and 0xfe during the boot, 0x1 with the display on, 0x1fe after the lock
 * button.)
 */
#define TOUCH_MODE_WAKE         0xfe
#define TOUCH_MODE_OFF          0xff
static volatile int touch_mode;

/*
 * Boot-arg touch_report_interval=US (or touch_hz=N): the interval the touch screen tells the event
 * server it produces samples at, and the flag that asks for the measured sample rate in the log.
 */
static int report_interval_us;

/* t120=1 below (the frame-rate restriction of QuartzCore); declared here for service_set_property() */
static int t120_wanted(void);

/* What the event server tells a service of ours: said once per name, to learn what there is. */
static Boolean
service_set_property(__unused void *target, void *refcon, __unused IOHIDServiceClientRef service, CFStringRef key,
    CFTypeRef value)
{
	static CFMutableSetRef told;
	char name[96] = "?", text[160] = "?";
	CFStringRef description;

	/* the last thing the event server does when it opens a service; see make_service() */
	if (key != NULL && value != NULL && CFEqual(key, CFSTR("DeviceOpenedByEventSystem")) &&
	    CFGetTypeID(value) == CFBooleanGetTypeID() && CFBooleanGetValue(value)) {
		((struct service *)refcon)->opened = true;
	}
	if (key != NULL && value != NULL && CFEqual(key, CFSTR("TouchDetectionMode")) && CFGetTypeID(value) == CFNumberGetTypeID()) {
		int mode = 0;

		CFNumberGetValue(value, kCFNumberIntType, &mode);
		if (mode != touch_mode) {
			say("hakios: input: touch detection mode %#x\n", mode);
		}
		touch_mode = mode;
	}
	/*
	 * A test run, boot 1, 21:50:20.992: right after the service is made and told 4166 us, the event
	 * server sets "ReportInterval" = 0 and "BatchInterval" = 1. Zero there is a client's "no
	 * preference", not a rate; keeping it would let the server treat the panel as a device that never
	 * said how fast it is. Put our interval back into the dictionary copyProperty() answers from.
	 */
	if (key != NULL && value != NULL && CFEqual(key, CFSTR("ReportInterval")) && CFGetTypeID(value) == CFNumberGetTypeID()) {
		long interval = 0;

		CFNumberGetValue((CFNumberRef)value, kCFNumberLongType, &interval);
		if (interval == 0 && report_interval_us > 0) {
			CFNumberRef kept = number(report_interval_us);

			CFDictionarySetValue(((struct service *)refcon)->properties, CFSTR("ReportInterval"), kept);
			CFRelease(kept);
			say("hakios: input: ReportInterval 0 from the event server: kept %d us\n", report_interval_us);
			/*
			 * t120=1: refuse the zero as well. Keeping it in our dictionary was not enough: the
			 * event server's own BKIOHIDService still printed "reportInterval:0 batchInterval:1"
			 * when it attached the digitizer (TEST3, 21:50:21.092), so the number it caches is the
			 * one it set, not the one copyProperty() answers afterwards. A set that fails leaves
			 * the property as it was.
			 */
			if (t120_wanted()) {
				say("hakios: input: t120=1: the event server's ReportInterval 0 refused; it stays %d us\n",
				    report_interval_us);
				return false;
			}
		}
	}
	if (told == NULL) {
		told = CFSetCreateMutable(NULL, 0, &kCFTypeSetCallBacks);
	}
	if (key != NULL && !CFSetContainsValue(told, key) && CFSetGetCount(told) < 24) {
		CFSetAddValue(told, key);
		CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8);
		description = value ? CFCopyDescription(value) : NULL;
		if (description != NULL) {
			CFStringGetCString(description, text, sizeof(text), kCFStringEncodingUTF8);
			CFRelease(description);
		}
		say("hakios: input: the event server sets \"%s\" = %s\n", name, text);
	}
	return true;
}

static void
service_notification(__unused void *target, __unused void *refcon, __unused IOHIDServiceClientRef service,
    __unused uint32_t type, __unused CFDictionaryRef property)
{
}

static const struct virtual_service_callbacks service_callbacks = {
	.version = 2, .notification = service_notification, .setProperty = service_set_property,
	.copyProperty = service_copy_property,
};

/*
 * A HID service of ours inside the event server: built in, with one usage.
 *
 * The event server is this very program, and it is still starting. A client that reaches it at
 * the wrong moment of that (backboardd's "HID system open ... start": the connection is made
 * and then replaced, "IOHIDEventSystemServer died. Reestablishing connection.") is left with a
 * service the server cannot talk to and never opens -- and a touch screen that backboardd waits
 * for in vain ("still waiting for a main screen digitizer"). When that moment comes depends on
 * how fast the machine is and on how many processors it has, so no fixed delay avoids it:
 * the service is made again until the server has opened it.
 */
static IOHIDServiceClientRef
make_service(IOHIDEventSystemClientRef client, const char *product, int page, int usage, bool display)
{
	struct service *made = calloc(1, sizeof(*made));
	IOHIDServiceClientRef service = NULL;
	CFMutableDictionaryRef properties = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFMutableDictionaryRef pair = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFStringRef name = CFStringCreateWithCString(NULL, product, kCFStringEncodingUTF8);
	CFNumberRef page_number = number(page), usage_number = number(usage), zero = number(0);
	CFArrayRef pairs;

	CFDictionarySetValue(pair, CFSTR("DeviceUsagePage"), page_number);
	CFDictionarySetValue(pair, CFSTR("DeviceUsage"), usage_number);
	pairs = CFArrayCreate(NULL, (const void **)&pair, 1, &kCFTypeArrayCallBacks);
	CFDictionarySetValue(properties, CFSTR("PrimaryUsagePage"), page_number);
	CFDictionarySetValue(properties, CFSTR("PrimaryUsage"), usage_number);
	CFDictionarySetValue(properties, CFSTR("DeviceUsagePage"), page_number);
	CFDictionarySetValue(properties, CFSTR("DeviceUsage"), usage_number);
	CFDictionarySetValue(properties, CFSTR("DeviceUsagePairs"), pairs);
	CFDictionarySetValue(properties, CFSTR("Built-In"), kCFBooleanTrue);
	CFDictionarySetValue(properties, CFSTR("Transport"), CFSTR("SPI"));
	CFDictionarySetValue(properties, CFSTR("Manufacturer"), CFSTR("redwood"));
	CFDictionarySetValue(properties, CFSTR("Product"), name);
	CFDictionarySetValue(properties, CFSTR("VendorID"), zero);
	CFDictionarySetValue(properties, CFSTR("ProductID"), zero);
	if (display) {
		CFDictionarySetValue(properties, CFSTR("DisplayIntegrated"), kCFBooleanTrue);
		/*
		 * The event server asks every service for "ReportInterval" (the logs: "the event server asks
		 * for property "ReportInterval", which we do not have"); without it IOHIDService keeps
		 * reportInterval 0 and batchInterval 1, i.e. "the device never said how fast it is". Saying it
		 * lets the server's delivery timer and the clients that care about the digitizer's cadence
		 * expect the rate we really produce (boot-arg touch_report_interval=US, or touch_hz=N).
		 */
		if (report_interval_us > 0) {
			CFNumberRef interval = number(report_interval_us);

			CFDictionarySetValue(properties, CFSTR("ReportInterval"), interval);
			CFRelease(interval);
		}
	}
	/* the dictionary stays: it is what service_copy_property() answers from */
	made->properties = properties;
	for (int attempt = 1; attempt <= 20; attempt++) {
		made->opened = false;
		service = IOHIDVirtualServiceClientCreateWithCallbacks(client, properties, &service_callbacks, NULL, made);
		if (service == NULL) {
			break;
		}
		for (int tenths = 0; tenths < 20 && !made->opened; tenths++) {
			usleep(100000);
		}
		if (made->opened) {
			break;
		}
		say("hakios: input: the event server has not opened \"%s\" (attempt %d): making it again\n", product, attempt);
		IOHIDVirtualServiceClientRemove(service);
		CFRelease(service);
		service = NULL;
	}
	return service;
}

/* One frame of the touch screen: the hand, and under it every finger that is down or has just lifted. */
static void
send_touch(IOHIDServiceClientRef screen, const struct hakios_touch *t)
{
	uint32_t change = t->type == HAKIOS_TOUCH_MOVE ? DIGITIZER_POSITION : DIGITIZER_RANGE | DIGITIZER_TOUCH;
	IOHIDEventRef hand, finger;
	bool any = false;
	unsigned f = t->finger;

	if (f >= MAX_FINGERS || (t->type != HAKIOS_TOUCH_DOWN && !fingers[f].touching)) {
		return;
	}
	fingers[f].touching = t->type != HAKIOS_TOUCH_UP;
	fingers[f].x = t->x / 65535.0;
	fingers[f].y = t->y / 65535.0;
	if (t->type == HAKIOS_TOUCH_DOWN) {
		fingers[f].edge = fingers[f].x < EDGE_SIDE || fingers[f].x > 1 - EDGE_SIDE || fingers[f].y < EDGE_TOP ||
		    fingers[f].y > 1 - EDGE_BOTTOM;
	}
	for (unsigned i = 0; i < MAX_FINGERS; i++) {
		any |= fingers[i].touching;
	}

	hand = IOHIDEventCreateDigitizerEvent(NULL, t->time, DIGITIZER_HAND, 0, 0, change & ~DIGITIZER_RANGE, 0, fingers[f].x,
	    fingers[f].y, 0, 0, 0, 0, any, any, 0);
	IOHIDEventSetIntegerValue(hand, FIELD_DIGITIZER_DISPLAY_INTEGRATED, 1);
	IOHIDEventSetIntegerValue(hand, FIELD_IS_BUILT_IN, 1);
	for (unsigned i = 0; i < MAX_FINGERS; i++) {
		if (!fingers[i].touching && i != f) {
			continue;
		}
		finger = IOHIDEventCreateDigitizerFingerEvent(NULL, t->time, i + 1, i + 2,
		    (i == f ? change : 0) | (fingers[i].edge ? DIGITIZER_FROM_EDGE_TIP : 0), fingers[i].x, fingers[i].y, 0,
		    fingers[i].touching ? 1.0 : 0.0, 0, fingers[i].touching, fingers[i].touching, 0);
		IOHIDEventSetIntegerValue(finger, FIELD_DIGITIZER_DISPLAY_INTEGRATED, 1);
		IOHIDEventAppendEvent(hand, finger, 0);
		CFRelease(finger);
	}
	IOHIDVirtualServiceClientDispatchEvent(screen, hand);
	CFRelease(hand);
}

/*
 * Whether the side button is held right now, for our code in SpringBoard (inject_sb.c,
 * lock_long_press()): kept as the state of a Darwin notification, 2 = held, 1 = released
 * (0, what a name nobody has set says, = not known), and set before the event is sent.
 */
#define LOCK_DOUBLE_MS 420

static void
publish_lock_button(bool down)
{
	static int token = NOTIFY_TOKEN_INVALID;
	static int double_token = NOTIFY_TOKEN_INVALID;
	static mach_timebase_info_data_t tb;
	static uint64_t last_up;
	static unsigned presses, doubles;
	uint64_t now = mach_absolute_time();

	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	if (token == NOTIFY_TOKEN_INVALID && notify_register_check("com.hakios.button.lock", &token) != NOTIFY_STATUS_OK) {
		token = NOTIFY_TOKEN_INVALID;
	}
	if (double_token == NOTIFY_TOKEN_INVALID &&
	    notify_register_check("com.hakios.button.lock.double", &double_token) != NOTIFY_STATUS_OK) {
		double_token = NOTIFY_TOKEN_INVALID;
	}
	if (!down) {
		uint64_t limit = (uint64_t)LOCK_DOUBLE_MS * 1000000ULL * tb.denom / (tb.numer ? tb.numer : 1);
		uint64_t gap = last_up != 0 && now >= last_up ? now - last_up : UINT64_MAX;
		presses = gap <= limit ? presses + 1 : 1;
		last_up = now;
		if (presses >= 2) {
			presses = 0;
			if (double_token != NOTIFY_TOKEN_INVALID) {
				notify_set_state(double_token, ++doubles);
				notify_post("com.hakios.button.lock.double");
			}
			say("hakios: input: side button double-press (#%u): requesting demo pay card\n", doubles);
		}
	}
	if (token != NOTIFY_TOKEN_INVALID) {
		notify_set_state(token, down ? 2 : 1);
	}
}

static void
send_button(IOHIDServiceClientRef buttons, const struct hakios_touch *t)
{
	uint32_t usage = t->finger == HAKIOS_BUTTON_LOCK ? HID_USAGE_POWER : t->finger == HAKIOS_BUTTON_HOME ? HID_USAGE_MENU :
	    t->finger == HAKIOS_BUTTON_VOLUME_UP ? HID_USAGE_VOLUME_UP : t->finger == HAKIOS_BUTTON_VOLUME_DOWN ?
	    HID_USAGE_VOLUME_DOWN : 0;
	IOHIDEventRef event;

	if (usage == 0) {
		return;
	}
	if (t->finger == HAKIOS_BUTTON_LOCK) {
		publish_lock_button(t->type == HAKIOS_BUTTON_DOWN);
	}
	event = IOHIDEventCreateKeyboardEvent(NULL, t->time, HID_PAGE_CONSUMER, usage, t->type == HAKIOS_BUTTON_DOWN, 0);
	IOHIDEventSetIntegerValue(event, FIELD_IS_BUILT_IN, 1);
	IOHIDVirtualServiceClientDispatchEvent(buttons, event);
	CFRelease(event);
}

/*
 * Boot-arg touch_lat=1: a line for every touch sample, "tl: i TYPE posted US read US sent US" -- when
 * the kernel stamped it, when this thread had it, when the event system had the event -- in
 * microseconds of mach_absolute_time, the kernel's own time (tools/latency.py).
 */
static bool touch_latency;
static mach_timebase_info_data_t timebase;

static uint64_t
micros(uint64_t absolute)
{
	return absolute * timebase.numer / timebase.denom / 1000;
}

static void *
input_thread(__unused void *arg)
{
	static const int types[] = { HID_CLIENT_SIMPLE, HID_CLIENT_RATE_CONTROLLED };
	IOHIDEventSystemClientRef client = NULL;
	IOHIDServiceClientRef screen = NULL, buttons = NULL;
	struct hakios_touch t;
	unsigned count = 0, waking = 0;         /* waking: the fingers whose touch went into waking the display */
	int device;

	pthread_setname_np("redwood input");
	{
		char arguments[4096] = "";
		size_t size = sizeof(arguments) - 1;

		if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
			const char *rate = strstr(arguments, "touch_report_interval=");

			touch_latency = strstr(arguments, "touch_lat=1") != NULL;
			if (rate != NULL) {
				report_interval_us = (int)strtoul(rate + strlen("touch_report_interval="), NULL, 0);
			} else if ((rate = strstr(arguments, "touch_hz=")) != NULL) {
				unsigned long hz = strtoul(rate + strlen("touch_hz="), NULL, 0);

				if (hz >= 30 && hz <= 2000) {
					report_interval_us = (int)(1000000 / hz);
				}
			}
			if (report_interval_us < 0 || report_interval_us > 100000) {
				report_interval_us = 0;
			}
		}
		mach_timebase_info(&timebase);
	}
	device = open(HAKIOS_TOUCH_DEVICE, O_RDONLY);
	if (device < 0) {
		say("hakios: input: %s: %s\n", HAKIOS_TOUCH_DEVICE, strerror(errno));
		return NULL;
	}
	sleep(3);                       /* let backboardd get as far as starting its event server */
	for (unsigned i = 0; screen == NULL && i < sizeof(types) / sizeof(types[0]); i++) {
		/* this waits until the server (this very program) answers */
		client = IOHIDEventSystemClientCreateWithType(NULL, types[i], NULL);
		if (client == NULL) {
			say("hakios: input: no HID client of type %d\n", types[i]);
			continue;
		}
		IOHIDEventSystemClientScheduleWithDispatchQueue(client, dispatch_queue_create("redwood.input", NULL));
		screen = make_service(client, "HakiOS touch screen", HID_PAGE_DIGITIZER, HID_USAGE_TOUCH_SCREEN, true);
		if (screen == NULL) {
			say("hakios: input: a HID client of type %d may not create services\n", types[i]);
		}
	}
	if (screen != NULL) {
		buttons = make_service(client, "HakiOS buttons", HID_PAGE_CONSUMER, HID_USAGE_CONSUMER_CONTROL, false);
	}
	say("hakios: input: touch screen service %p, buttons %p\n", (void *)screen, (void *)buttons);
	if (report_interval_us > 0) {
		say("hakios: input: ReportInterval %d us told to the event server\n", report_interval_us);
	}
	dispatch_semaphore_signal(input_services_made); /* see wait_for_als_arrival() */
	if (screen == NULL) {
		return NULL;
	}

	uint64_t rate_start_us = 0, last_us = 0, worst_gap_us = 0;
	unsigned rate_count = 0;

	while (read(device, &t, sizeof(t)) == (ssize_t)sizeof(t)) {
		uint64_t read_at = mach_absolute_time(), now_us = micros(read_at);

		/*
		 * Boot-arg touch_report_interval= (or touch_hz=) also asks for the measured rate: what the
		 * kernel posted per second and the longest gap between two samples, i.e. the size of the
		 * stutter a scroll can show. 1200 samples is about 5 s at 240 Hz.
		 */
		if (report_interval_us > 0) {
			if (last_us != 0 && now_us - last_us > worst_gap_us) {
				worst_gap_us = now_us - last_us;
			}
			last_us = now_us;
			if (rate_start_us == 0) {
				rate_start_us = now_us;
			}
			if (++rate_count >= 1200) {
				double span_ms = (double)(now_us - rate_start_us) / 1000.0;

				say("hakios: input: %u samples in %.0f ms (%.0f a second, the longest gap %.1f ms)\n", rate_count,
				    span_ms, span_ms > 0 ? rate_count * 1000.0 / span_ms : 0.0, (double)worst_gap_us / 1000.0);
				rate_count = 0;
				rate_start_us = now_us;
				worst_gap_us = 0;
			}
		}

		if (count++ < 4) {
			say("hakios: input: sample type %u finger %u at %u %u\n", t.type, t.finger, t.x, t.y);
		}
		if (t.type > HAKIOS_TOUCH_UP) {
			if (buttons != NULL) {
				send_button(buttons, &t);
			}
		} else if (t.type == HAKIOS_TOUCH_DOWN && (touch_mode & 0xff) == TOUCH_MODE_WAKE && buttons != NULL) {
			/*
			 * The display is off and a tap is to wake it. The lock button is what wakes it here:
			 * press it for the finger, and keep the rest of this touch to ourselves.
			 */
			struct hakios_touch press = { .time = t.time, .type = HAKIOS_BUTTON_DOWN, .finger = HAKIOS_BUTTON_LOCK };

			send_button(buttons, &press);
			press.type = HAKIOS_BUTTON_UP;
			send_button(buttons, &press);
			waking |= 1u << (t.finger & 31);
		} else if (waking & (1u << (t.finger & 31))) {
			if (t.type == HAKIOS_TOUCH_UP) {
				waking &= ~(1u << (t.finger & 31));
			}
		} else {
			send_touch(screen, &t);
			if (touch_latency) {
				say("tl: i %u posted %llu read %llu sent %llu\n", t.type, micros(t.time), micros(read_at),
				    micros(mach_absolute_time()));
			}
		}
	}
	say("hakios: input: %s: %s\n", HAKIOS_TOUCH_DEVICE, strerror(errno));
	return NULL;
}

static void
input_start(void)
{
	pthread_t thread;

	input_services_made = dispatch_semaphore_create(0);
	if (pthread_create(&thread, NULL, input_thread, NULL) == 0) {
		pthread_detach(thread);
	}
}

/* ---- containermanagerd ---------------------------------------------------------------------------- */

static BOOL
personas_are_supported(__unused id self, __unused SEL selector)
{
	return NO;
}

/* n03_f38_cm_dac */
static int g_f38_cm_dac_fix;

static int
f38_cm_mkdir(const char *path, mode_t mode)
{
	vayu_container_path_kind_t kind;
	uint32_t want_uid = 0, want_gid = 0, want_mode = (uint32_t)mode;
	int rc;

	if (!g_f38_cm_dac_fix || path == NULL) {
		return mkdir(path, mode);
	}
	kind = vayu_container_path_kind(path);
	if (kind != VAYU_CPATH_NONE) {
		(void)vayu_container_desired_dac(kind, (uint32_t)geteuid(), (uint32_t)getegid(),
		    (uint32_t)mode, &want_uid, &want_gid, &want_mode);
		rc = mkdir(path, (mode_t)want_mode);
		if (rc == 0 && kind == VAYU_CPATH_WRITABLE_SUBDIR && want_uid == VAYU_F38_MOBILE_UID) {
			(void)chown(path, (uid_t)want_uid, (gid_t)want_gid);
			(void)chmod(path, (mode_t)want_mode);
		}
		return rc;
	}
	return mkdir(path, mode);
}

static int
f38_cm_chmod(const char *path, mode_t mode)
{
	if (g_f38_cm_dac_fix && path != NULL) {
		vayu_container_path_kind_t kind = vayu_container_path_kind(path);
		if (kind != VAYU_CPATH_NONE) {
			uint32_t u = 0, g = 0, want_mode = (uint32_t)mode;
			(void)vayu_container_desired_dac(kind, VAYU_F38_MOBILE_UID, VAYU_F38_MOBILE_GID,
			    (uint32_t)mode, &u, &g, &want_mode);
			mode = (mode_t)want_mode;
		}
	}
	return chmod(path, mode);
}

static int
f38_cm_chown(const char *path, uid_t owner, gid_t group)
{
	if (g_f38_cm_dac_fix && path != NULL) {
		vayu_container_path_kind_t kind = vayu_container_path_kind(path);
		if (kind == VAYU_CPATH_WRITABLE_SUBDIR || kind == VAYU_CPATH_CACHE_DB_FILE) {
			uint32_t want_uid = (uint32_t)owner, want_gid = (uint32_t)group, m = 0;
			(void)vayu_container_desired_dac(kind, (uint32_t)owner, (uint32_t)group,
			    0755u, &want_uid, &want_gid, &m);
			owner = (uid_t)want_uid;
			group = (gid_t)want_gid;
		}
	}
	return chown(path, owner, group);
}

static void
container_manager_fixes(void)
{
	char bargs[VAYU_F38_BOOTARGS_BUF];
	size_t bsz = sizeof(bargs) - 1;
	memset(bargs, 0, sizeof(bargs));
	if (sysctlbyname("kern.bootargs", bargs, &bsz, NULL, 0) == 0) {
		bargs[bsz < sizeof(bargs) ? bsz : sizeof(bargs) - 1] = 0;
		if (vayu_f38_store_policy(bargs).container_dac_fix) {
			g_f38_cm_dac_fix = 1;
			say("hakios: container manager: f38 runtime DAC fix enabled (vayu_container_dac_fix=1)\n");
		}
	}
	Class cls = objc_getClass("MCMUserIdentityCache");
	Method method = cls ? class_getClassMethod(cls, sel_registerName("personasAreSupported")) : NULL;
	IMP original = method ? method_getImplementation(method) : NULL;

	if (original == NULL || (uintptr_t)original != 0x1c3ea6298UL + slide) {
		say("hakios: +[MCMUserIdentityCache personasAreSupported]: found %#lx, not what was expected; left alone\n",
		    original ? (uintptr_t)original - slide : 0);
		return;
	}
	method_setImplementation(method, (IMP)personas_are_supported);
	say("hakios: container manager: no personas\n");
}

/* ---------------------------------------------------------------------------------------------- */

/*
 * An OpenGL ES implementation for CoreAnimation (src/eagl.c, Mesa behind it): loaded, it puts
 * itself behind EAGLContext, and the renderer the server then gets is the OpenGL ES one. That
 * is worth it where a GPU does the drawing, and only there: on the phone, when the kernel has
 * started the GPU and keeps it (boot-arg gpu=1), which the service HakiosGPU says (it is there
 * before the first program runs, or not at all). Everywhere else -- QEMU, a run without the
 * boot-arg, a phone without the GPU's firmware in the image, a GPU that did not start --
 * nothing is loaded, and CoreAnimation draws with its own software renderer as in an image
 * without the library.
 * Boot-arg gl=0: not even with a GPU; gl=1: also without one, by Mesa's software driver (slow;
 * for working on eagl.c in QEMU).
 */
static void
opengl_es(void)
{
	char arguments[4096] = "";
	size_t size = sizeof(arguments) - 1;
	const char *argument;
	io_service_t gpu;
	void *library;
	int wanted = -1, told = 0;

	if (access(HAKIOS_GL, R_OK) != 0) {
		/*
		 * An image built without GL=1 (build.sh): nothing is wrong with this process or with the
		 * GPU, and there is nothing to fall back to -- CoreAnimation draws every frame with its own
		 * software rasterizer. Its own lines ("Software renderer! Simulating crash!") name the
		 * fallback and not the reason, so the reason is said here, once per window server.
		 */
		say("hakios: %s is not in this image (built without GL=1): "
		    "CoreAnimation keeps its software renderer\n", HAKIOS_GL);
		return;
	}
	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
		functions_said_yes(arguments);
		compile_shaders_said = strstr(arguments, "glcompile=1") != NULL;
		for (argument = arguments; (argument = strstr(argument, "gl=")) != NULL; argument += 3) {
			if (argument == arguments || argument[-1] == ' ') {
				wanted = argument[3] != '0';
				told = 1;
			}
		}
	}
	if (wanted < 0) {
		gpu = IOServiceGetMatchingService(0, IOServiceMatching("HakiosGPU"));
		wanted = gpu != 0;
		if (gpu != 0) {
			IOObjectRelease(gpu);
		}
	}
	if (!wanted) {
		say("hakios: %s: CoreAnimation keeps its software renderer\n", told ? "gl=0" : "no GPU to draw with");
		return;
	}
	if ((library = dlopen(HAKIOS_GL, RTLD_NOW)) == NULL) {
		say("hakios: %s: %s\n", HAKIOS_GL, dlerror());
		return;
	}
	gl_loaded = 1;
	gl_function_values = (void (*)(void *, unsigned, unsigned, size_t, size_t, const float *))dlsym(library,
	    "hakios_gl_function_values");
	gl_function_refused = (void (*)(unsigned))dlsym(library, "hakios_gl_function_refused");
}

/*
 * Boot-arg fb_120=1: CoreAnimation's 16.7 ms minimum frame duration, off for this process. The
 * display driver (MiniIOMobileFramebuffer.cpp) tells iOS of a refresh every panel frame; this is
 * the other half, the window server's own clock.
 *
 * QuartzCore reads the switch as an Info.plist key, not from the environment. In the 20F66
 * CADeviceInfo code, CADisableMinimumFrameDurationOnPhone is the CFString at 0x1d5b6b1b8 and is
 * passed to CFBundleGetValueForInfoDictionaryKey at 0x1884c2e2c; the spelling without "...OnPhone"
 * is 0x1d5b6b198 at 0x1884c2d70, with a CFPreferences fallback. The only key in that code that is
 * read with getenv() is CA_FORCE_TIMER (0x188364624). So setenv("CADisableMinimumFrameDuration")
 * does nothing: the key has to be answered for the bundle. The replacement below answers both
 * spellings with true when the boot arg asks for 120, and passes every other key through.
 */
static int
fb120_wanted(void)
{
	static int wanted = -1;

	if (wanted < 0) {
		char arguments[4096] = "";
		size_t size = sizeof(arguments) - 1;

		wanted = sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0 &&
		    strstr(arguments, "fb_120=1") != NULL;
	}
	return wanted;
}

static CFTypeRef
fb120_info_value(CFBundleRef bundle, CFStringRef key)
{
	static CFTypeRef (*original)(CFBundleRef, CFStringRef);

	if (original == NULL) {
		original = (CFTypeRef (*)(CFBundleRef, CFStringRef))dlsym(RTLD_NEXT, "CFBundleGetValueForInfoDictionaryKey");
	}
	if (fb120_wanted() && key != NULL &&
	    (CFEqual(key, CFSTR("CADisableMinimumFrameDurationOnPhone")) ||
	     CFEqual(key, CFSTR("CADisableMinimumFrameDuration")))) {
		return kCFBooleanTrue;
	}
	return original != NULL ? original(bundle, key) : NULL;
}

#define HAKIOS_INTERPOSE(replacement, replacee) \
	__attribute__((used)) static struct { const void *replacement; const void *replacee; } \
	_hakios_interpose_##replacee __attribute__((section("__DATA,__interpose"))) = \
	    { (const void *)(uintptr_t) &replacement, (const void *)(uintptr_t) &replacee }

HAKIOS_INTERPOSE(fb120_info_value, CFBundleGetValueForInfoDictionaryKey);
HAKIOS_INTERPOSE(f38_cm_mkdir, mkdir);
HAKIOS_INTERPOSE(f38_cm_chmod, chmod);
HAKIOS_INTERPOSE(f38_cm_chown, chown);

/*
 * Boot-arg t120=1: the rest of "120 Hz while a finger is down".
 *
 * What TEST3 proved: the panel's clock is 120 (vayu-vsync: 3600 frames in 30 s), and with fb_120=1
 * CoreAnimation's 16.7 ms minimum frame duration is off for backboardd and SpringBoard, so menu
 * transitions run at 120. A scroll that a finger drives still runs at 60. The floor is not the only
 * switch: QuartzCore keeps a *frame-rate restriction* for displays it does not take for a ProMotion
 * one, and an iPhone X's identity is not; whatever UIKit asks for, the display link (UIScrollView's,
 * and backboardd's own digitizer scheduler, BKDigitizerEventSchedulerWithDisplayLink) is clamped to
 * the display's "maximum" frames per second, which for this identity is 60.
 *
 * The restriction is a byte in QuartzCore. In 20F66 the switch names are 207 C strings at
 * 0x1d5b57720 and the answers are bytes at 0x1e1f6b790 (both in the shared cache's QuartzCore,
 * uuid dc2dd4c1-7866-3443-8050-fc915a0204c1):
 *
 *   index 113  "CA_ENABLE_ALL_FRAME_RATES"                (0x1882cea0c)
 *   index 118  "CA_ENABLE_HIGH_FRAME_RATE_RESTRICTION"    (0x1883ac018)
 *   index 119  "CA_FORCE_120HZ"                           (0x1e1f6b807; read at 0x18828b294 and
 *                                                          0x188306184, both in the display's
 *                                                          frame-rate arbitration, and both skip
 *                                                          the clamp when it is set)
 *
 * QuartzCore fills that table from the environment once, at a moment this constructor cannot see, so
 * the bytes are written directly as well -- after checking the image's uuid and the CA_FORCE_120HZ
 * string, so a different cache is left alone -- and written again on a timer in case the fill
 * happens after us.
 */
static const unsigned char t120_quartzcore_uuid[16] = {
	0xdc, 0x2d, 0xd4, 0xc1, 0x78, 0x66, 0x34, 0x43, 0x80, 0x50, 0xfc, 0x91, 0x5a, 0x02, 0x04, 0xc1,
};

/* offsets from QuartzCore's mach header, 20F66 (see above): 0x1e1f6b790 - 0x18827b000, etc. */
#define T120_QC_SETTINGS        0x59cf0790UL
#define T120_QC_MARKER          0x31a55bUL      /* 0x18859555b: "CA_FORCE_120HZ" */
#define T120_QC_FORCE_120HZ     119
#define T120_QC_ALL_FRAME_RATES 113
#define T120_QC_RESTRICTION     118
#define T120_QC_FLOOR           0x54cc4e28UL   /* 0x1dcf3fe28: the cached answer of
                                                     CADisableMinimumFrameDurationOnPhone */

/*
 * The rest of the switches, same table (see the note above t120_poke):
 *
 *   16  CA_ALWAYS_RENDER                     (0x1e1f6b7a0, read at 0x1884ed7e8)
 *   53  CA_DISABLE_DISPLAY_IDLE              (0x1e1f6b7c5, read at 0x1882f619c: with it set the
 *                                            display's frame-rate update skips the idle path)
 *  114  CA_ENABLE_FRAME_RATE_ARBITRATION     (0x1e1f6b802, read at 0x188393484)
 *  115  CA_PRINT_FRAME_RATE_ARBITRATION      (0x1e1f6b803, read in the arbitration's logging; the
 *                                            line is "Frame Rate Reasons %ld")
 *  124  CA_VELOCITY_FRAME_RATE_UNCONSTRAINED (0x1e1f6b80c, read at 0x18842a8c0: with it set the
 *                                            velocity-derived rate no longer takes the minimum)
 */
#define T120_QC_ALWAYS_RENDER   16
#define T120_QC_DISABLE_IDLE    53
#define T120_QC_FR_ARBITRATION  114
#define T120_QC_FR_PRINT        115
#define T120_QC_VELOCITY_FREE   124
#define T120_QC_REDUCED_VSYNC   116
#define T120_QC_DISABLE_VEL     125

/* t120_<name>=1 in the boot arguments. Deliberately not strstr(name) on "t120=1": the flags are
 * separate variables of one experiment each. */
static int
t120_switch(const char *name)
{
	char arguments[4096] = "";
	char wanted[32];
	size_t size = sizeof(arguments) - 1;

	if (!t120_wanted() || snprintf(wanted, sizeof(wanted), "%s=1", name) >= (int)sizeof(wanted)) {
		return 0;
	}
	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0) {
		return 0;
	}
	return strstr(arguments, wanted) != NULL;
}

static int
t120_wanted(void)
{
	static int wanted = -1;

	if (wanted < 0) {
		char arguments[4096] = "";
		size_t size = sizeof(arguments) - 1;

		wanted = sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0 &&
		    strstr(arguments, "t120=1") != NULL;
	}
	return wanted;
}

/* the loaded image whose LC_UUID is `uuid`, or NULL */
static const struct mach_header_64 *
t120_image(const unsigned char uuid[16])
{
	for (uint32_t i = 0; i < _dyld_image_count(); i++) {
		const struct mach_header_64 *header = (const struct mach_header_64 *)_dyld_get_image_header(i);
		const unsigned char *command;

		if (header == NULL || header->magic != MH_MAGIC_64) {
			continue;
		}
		command = (const unsigned char *)(header + 1);
		for (uint32_t c = 0; c < header->ncmds; c++) {
			const struct load_command *lc = (const struct load_command *)command;

			if (lc->cmdsize < sizeof(*lc)) {
				break;
			}
			if (lc->cmd == LC_UUID && memcmp(((const struct uuid_command *)lc)->uuid, uuid, 16) == 0) {
				return header;
			}
			command += lc->cmdsize;
		}
	}
	return NULL;
}

static void
t120_poke(const char *who)
{
	const struct mach_header_64 *quartzcore;
	volatile unsigned char *settings, *floor;

	if (!t120_wanted()) {
		return;
	}
	quartzcore = t120_image(t120_quartzcore_uuid);
	if (quartzcore == NULL) {
		return;                          /* this process has no CoreAnimation */
	}
	if (memcmp((const char *)quartzcore + T120_QC_MARKER, "CA_FORCE_120HZ", 14) != 0) {
		say("hakios: %s: t120=1: QuartzCore at %p has no CA_FORCE_120HZ where 20F66 has it; left alone\n", who,
		    quartzcore);
		return;
	}
	settings = (volatile unsigned char *)quartzcore + T120_QC_SETTINGS;
	{
		int slevel = t120s_enabled();
		unsigned char want_all = slevel >= 2 ? 0 : 1;
		unsigned char want_f120 = slevel >= 3 ? 0 : 1;
		unsigned char want_disvel = slevel >= 3 ? 1 : settings[T120_QC_DISABLE_VEL];
		unsigned char want_redvs = slevel >= 3 ? 0 : settings[T120_QC_REDUCED_VSYNC];
		if (settings[T120_QC_FORCE_120HZ] != want_f120 || settings[T120_QC_RESTRICTION] != 0 ||
		    settings[T120_QC_ALL_FRAME_RATES] != want_all ||
		    settings[T120_QC_DISABLE_VEL] != want_disvel ||
		    settings[T120_QC_REDUCED_VSYNC] != want_redvs) {
			settings[T120_QC_FORCE_120HZ] = want_f120;
			settings[T120_QC_ALL_FRAME_RATES] = want_all;
			settings[T120_QC_RESTRICTION] = 0;
			settings[T120_QC_DISABLE_VEL] = want_disvel;
			settings[T120_QC_REDUCED_VSYNC] = want_redvs;
			say("hakios: %s: t120=1: QuartzCore settings (CA_FORCE_120HZ=%u, "
			    "CA_ENABLE_ALL_FRAME_RATES=%u, CA_DISABLE_VELOCITY_TRACKING=%u, CA_ENABLE_HIGH_FRAME_RATE_RESTRICTION=0)\n",
			    who, want_f120, want_all, want_disvel);
		}
	}
	floor = (volatile unsigned char *)quartzcore + T120_QC_FLOOR;
	if (*floor == 0) {
		*floor = 1;
		say("hakios: %s: t120=1: CADisableMinimumFrameDurationOnPhone's cached answer is 1 (byte %p)\n", who,
		    floor);
	}
	/*
	 * t120_idle=1: CA_DISABLE_DISPLAY_IDLE. TEST11 kept the display at 30 a second in two of the
	 * five runs where a finger was down for longer than 200 ms (tl: s intervals: 33 ms median for
	 * 0.81 s and 0.25 s), while three other runs were at 7.8-8.2 ms (120). The idle path is what
	 * those two are: with this byte set the display's frame-rate update at 0x1882f619c does not
	 * take it. It is a separate flag because it costs power in every idle second.
	 */
	if (t120_switch("t120_idle") && settings[T120_QC_DISABLE_IDLE] != 1) {
		settings[T120_QC_DISABLE_IDLE] = 1;
		say("hakios: %s: t120_idle=1: CA_DISABLE_DISPLAY_IDLE=1 (the display no longer drops to its "
		    "idle rate)\n", who);
	}
	/* t120_vel=1: CA_VELOCITY_FRAME_RATE_UNCONSTRAINED -- a scroll's rate is not lowered because
	 * its velocity is below CA_VELOCITY_THRESHOLD_120HZ. */
	if (t120_switch("t120_vel") && settings[T120_QC_VELOCITY_FREE] != 1) {
		settings[T120_QC_VELOCITY_FREE] = 1;
		say("hakios: %s: t120_vel=1: CA_VELOCITY_FRAME_RATE_UNCONSTRAINED=1 (velocity no longer "
		    "lowers the frame rate)\n", who);
	}
	/* t120_always=1: CA_ALWAYS_RENDER -- the render server draws every refresh, changed or not. */
	if (t120_switch("t120_always") && settings[T120_QC_ALWAYS_RENDER] != 1) {
		settings[T120_QC_ALWAYS_RENDER] = 1;
		say("hakios: %s: t120_always=1: CA_ALWAYS_RENDER=1 (a frame every refresh)\n", who);
	}
	/* t120_frlog=1: the arbitration's own log. The next run's log should then carry "Frame Rate
	 * Reasons %ld" next to the frame-rate line, i.e. who asked for what. */
	if (t120_switch("t120_frlog")) {
		if (settings[T120_QC_FR_ARBITRATION] != 1 || settings[T120_QC_FR_PRINT] != 1) {
			settings[T120_QC_FR_ARBITRATION] = 1;
			settings[T120_QC_FR_PRINT] = 1;
			say("hakios: %s: t120_frlog=1: CA_ENABLE_FRAME_RATE_ARBITRATION=1, "
			    "CA_PRINT_FRAME_RATE_ARBITRATION=1\n", who);
		}
	}
}

static void
t120_setup(void)
{
	if (!t120_wanted()) {
		return;
	}
	setenv("CA_FORCE_120HZ", t120s_enabled() >= 3 ? "0" : "1", 1);
	setenv("CA_ENABLE_ALL_FRAME_RATES", t120s_enabled() >= 2 ? "0" : "1", 1);
	if (t120s_enabled() >= 3) {
		setenv("CA_DISABLE_VELOCITY_TRACKING", "1", 1);
		setenv("CA_ENABLE_REDUCED_SERVER_VSYNC_RENDER", "0", 1);
	}
	setenv("CA_ENABLE_HIGH_FRAME_RATE_RESTRICTION", "0", 1);
	if (t120_switch("t120_idle")) {
		setenv("CA_DISABLE_DISPLAY_IDLE", "1", 1);
	}
	if (t120_switch("t120_vel")) {
		setenv("CA_VELOCITY_FRAME_RATE_UNCONSTRAINED", "1", 1);
	}
	if (t120_switch("t120_always")) {
		setenv("CA_ALWAYS_RENDER", "1", 1);
	}
	if (t120_switch("t120_frlog")) {
		setenv("CA_ENABLE_FRAME_RATE_ARBITRATION", "1", 1);
		setenv("CA_PRINT_FRAME_RATE_ARBITRATION", "1", 1);
	}
	t120_poke(getprogname());
	t120s_install(1);
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_global_queue(0, 0), ^{
		t120_poke(getprogname());
		t120s_install(1);
	});
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC), dispatch_get_global_queue(0, 0), ^{
		t120_poke(getprogname());
		t120s_install(1);
	});
	if (t120s_enabled()) {
		dispatch_source_t tm = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_global_queue(0, 0));
		if (tm != NULL) {
			dispatch_source_set_timer(tm, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC), 30 * NSEC_PER_SEC, 2 * NSEC_PER_SEC);
			dispatch_source_set_event_handler(tm, ^{ t120_poke(getprogname()); t120s_install(1); });
			dispatch_resume(tm);
		}
	}
}

__attribute__((constructor))
static void
hakios_init(void)
{
	const char *name = getprogname();
	size_t length = 0;
	const void *cache = _dyld_get_shared_cache_range(&length);

	if (name == NULL || cache == NULL) {
		return;
	}
	slide = (uintptr_t)cache - CACHE_BASE;
	t120_setup();
	if (strcmp(name, "backboardd") == 0) {
		char arguments[4096] = "";
		size_t size = sizeof(arguments) - 1;

		/*
		 * Boot-arg ca_vbl=1: CoreAnimation's frame clock from the display driver's refresh
		 * notifications. QuartzCore takes them (IOMobileFramebufferEnableVSyncNotifications) only on
		 * the phones with an A7 to A10, or when CA_FORCE_TIMER is in the environment
		 * (CADeviceUseVBL()); on the iPhone X it runs a timer of its own instead (CADisplayTimer),
		 * whose phase it would set from the frame timings of a display driver this one is not.
		 *
		 * Boot-arg fb_120=1 (the display driver, MiniIOMobileFramebuffer.cpp): the display is said to
		 * be the panel's 120 Hz one, and the driver tells iOS of a refresh every panel frame.
		 *
		 * The clock is the other half, and it is not the one above: with the panel's timing armed
		 * (a test run: fb_hz=120 vayu_vsync=2 fb_vsync_div=1 fb_fit=1) the driver was already telling
		 * 120 refreshes a second and 29-59 frames a second (median 48) still reached the panel, 292 of 300
		 * intervals 10-18 ms -- a steady 60 with the copy at 1.0 ms. QuartzCore keeps a minimum frame
		 * duration (16.7 ms) on every display it does not take for a ProMotion one, and an iPhone X's
		 * identity is not; CADisableMinimumFrameDuration is its switch for that floor (the
		 * "...OnPhone" spelling is the same switch as an application's Info.plist key). The
		 * interposer above answers it for this process's bundle; the key is not read from the
		 * environment, so there is no setenv for it here. With the floor gone and the driver's
		 * notifications taken below, the window server's clock can run at the mode's 120.
		 */
		if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
			bool for120 = strstr(arguments, "fb_120=1") != NULL;

			if (for120) {
				say("hakios: fb_120=1: CoreAnimation's 16.7 ms minimum frame duration is off for the window server\n");
			}
			if (for120 || strstr(arguments, "ca_vbl=1") != NULL) {
				setenv("CA_FORCE_TIMER", "1", 1);
				say("hakios: %s: CoreAnimation is to take the display driver's refresh notifications\n",
				    for120 ? "fb_120=1" : "ca_vbl=1");
			}
		}
		/*
		 * Boot-arg caenv=NAME=VALUE (as many as wanted): into the window server's environment, for
		 * CoreAnimation's own switches (CA_LOG_TRIPLE_BUFFERING=1, CA_FORCE_DOUBLE_BUFFERING=1 ...).
		 */
		for (const char *argument = arguments; (argument = strstr(argument, "caenv=")) != NULL; argument += 6) {
			char setting[128];
			size_t length = strcspn(argument + 6, " ");
			char *equals;

			if ((argument != arguments && argument[-1] != ' ') || length == 0 || length >= sizeof(setting)) {
				continue;
			}
			memcpy(setting, argument + 6, length);
			setting[length] = 0;
			if ((equals = strchr(setting, '=')) != NULL) {
				*equals = 0;
				setenv(setting, equals + 1, 1);
				say("hakios: caenv: %s=%s for the window server\n", setting, equals + 1);
			}
		}
		opengl_es();
		window_server_fixes();
		/*
		 * brightness_fixes() is not used for now: with it backboardd no longer took our touch
		 * screen service for its own ("still waiting for a main screen digitizer"), whether the
		 * service was made before or after the touch processing starts. (Most likely it only
		 * moved the start of the event server onto the moment make_service() now knows how to
		 * survive; not tried again since, and until it is, the five seconds stay.)
		 */
		input_start();
	} else if (strncmp(name, "containermanagerd", 17) == 0) {
		container_manager_fixes();
	}
}
