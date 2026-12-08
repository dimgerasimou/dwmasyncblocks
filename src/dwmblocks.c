/* See LICENSE file for copyright and license details.
 *
 * dwmblocks is both the status bar daemon and its own CLI client. With no
 * arguments it runs as the daemon: one pipe and one fork()/exec() per block,
 * multiplexed through a single epoll instance alongside a signalfd catching
 * SIGALRM (the block timer), SIGUSR1 (update all) and each block's
 * SIGRTMIN+signal (update one, click), and the X connection, which reports
 * RESOURCE_MANAGER changes so colours and icon modes follow xrdb live, a
 * restart timer and the stdout of persistent blocks, which run for the
 * daemon's lifetime and print a line whenever their state changes.
 * Blocks print a line of Waybar-style JSON (text, class, and the rich and
 * plain forms); the daemon picks a form, colours it and builds the status
 * line.
 * Any other invocation (--update, --all, --restart, --list) instead acts
 * as a client: it finds the running daemon's
 * pid through a pidfile, signals or restarts it, and exits. Blocks are
 * declared in config.h, read by both modes.
 *
 * To understand everything else, start reading main().
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <time.h>
#include <ctype.h>
#include <unistd.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xresource.h>

#ifndef VERSION
#define VERSION "unknown"
#endif

#define CMDLENGTH    70
#define RAWLENGTH    8192
#define HEXLENGTH    8
#define ESCLENGTH    64
#define MAXSEGMENTS  8
#define BACKOFFMAX   60
#define STABLETIME   30
#define LENGTH(X)    (int)(sizeof(X) / sizeof(X[0]))
#define MAX(a, b)    (a > b ? a : b)

typedef const struct {
	const char* command;
	const unsigned int interval;
	const unsigned int signal;
	const unsigned int icons;
	const unsigned int persist;
} Block;

typedef const struct {
	const char* class;
	const char* hex;
} Colour;

typedef struct {
	const char* class;
	const char* text;
	const char* rich;
	const char* plain;
} Segment;

#include "config.h"

typedef enum {
	ACT_DAEMON = 0,
	ACT_ALL,
	ACT_RESTART,
	ACT_LIST,
	ACT_UPDATE,
} Action;

enum {
	OPT_ALL = 1000,
	OPT_RESTART,
	OPT_LIST,
	OPT_UPDATE,
	OPT_VERSION,
	OPT_HELP,
};

typedef struct {
	Action action;
	const char* blockname;
} Options;

/* Functions */
static void appendtext(char** dst, size_t* room, const char* s, size_t len, int* count);
void closepipe(int* fds);
void cmdlist(void);
void cmdrestart(void);
void cmdupdateall(void);
void cmdupdateblock(const char* name);
void die(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void execblock(int i, const char* button);
void execblocks(unsigned int time);
static void exportcolours(void);
static int findcolour(const char* class);
unsigned int gcd(unsigned int a, unsigned int b);
const char* get_name(void);
int getblocksignal(const char* name);
pid_t getdaemonpid(void);
void getpidfilepath(char* buf, size_t len);
int getstatus(char* str, char* strold);
void initblocknames(void);
void initialize(void);
static int ishexcolour(const char* s);
static void loadresources(void);
void lockpidfile(void);
static int options_parse(Options* o, const int argc, char* argv[]);
static int parsesegments(char* line, Segment* segs);
static void renderblock(int i);
void set_name(const char* name);
void setroot(void);
void setupsignals(void);
static int setupX(void);
void signalhandler(void);
static void persistdied(int i);
static void persistrestart(void);
static void persisttimer(void);
static void readpersist(int i);
static void spawnpersist(int i);
void statusloop(void);
static void xevents(void);
void termhandler(int signum);
void termination(void);
void updateblock(int i);
static void usage(void);
void validateblocks(void);
void warn(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

/* Variables */
static Display* dpy;
static int epollfd;
static struct epoll_event event;
static unsigned int execlock = 0;
static unsigned int maxinterval = 1;
static int pidfd = -1;
static char pidfilepath[PATH_MAX];
static int pipes[LENGTH(blocks)][2];
static unsigned short int proccesscontinue = 1;
static const char* program_name;
static Window root;
static int screen;
static int signalFD;
static unsigned int timer = 0;
static unsigned int timertick = 0;
static void (*writestatus) (void) = setroot;

static char hexes[LENGTH(colours)][HEXLENGTH];
static unsigned int icons[LENGTH(blocks)];
static char raws[LENGTH(blocks)][RAWLENGTH];
static unsigned int classwarned = 0;

/* Persistent blocks; event ids after the block pipes, signalfd, X and timer. */
#define PERSISTID(i) ((uint32_t)(LENGTH(blocks) + 3 + (i)))
static int timerFD = -1;
static int pfds[LENGTH(blocks)];
static pid_t ppids[LENGTH(blocks)];
static char pbufs[LENGTH(blocks)][RAWLENGTH];
static size_t plens[LENGTH(blocks)];
static long long pstarts[LENGTH(blocks)];
static long long pdeadlines[LENGTH(blocks)];
static unsigned int pbackoffs[LENGTH(blocks)];

static char outputs[LENGTH(blocks)][CMDLENGTH * 4 + MAXSEGMENTS * 2 * ESCLENGTH + 2 + CLICKABLE_BLOCKS];
static char statusbar[2][LENGTH(blocks) * (LENGTH(outputs[0]) - 1) + (LENGTH(blocks) - 1 + LEADING_DELIMITER) * (LENGTH(DELIMITER) - 1) + LENGTH(STATUS_SUFFIX)];
static char blocknames[LENGTH(blocks)][CMDLENGTH];

/* Copies whole UTF-8 characters until CMDLENGTH visible ones have been
 * written in total across the block, or the buffer is full. */
static void
appendtext(char** dst, size_t* room, const char* s, size_t len, int* count)
{
	size_t j = 0;

	while (j < len && *count < CMDLENGTH) {
		size_t n = 1;
		unsigned char ch = (unsigned char)s[j];

		while ((ch & 0xc0) > 0x80) {
			ch = (unsigned char)(ch << 1);
			n++;
		}
		if (j + n > len || n >= *room)
			break;

		memcpy(*dst, s + j, n);
		*dst += n;
		*room -= n;
		j += n;
		(*count)++;
	}
	**dst = '\0';
}

void
closepipe(int* fds)
{
	close(fds[0]);
	close(fds[1]);
}

void
cmdlist(void)
{
	for (int i = 0; i < LENGTH(blocks); i++)
		puts(blocknames[i]);
}

void
cmdrestart(void)
{
	char path[PATH_MAX];
	char self[PATH_MAX];
	ssize_t len;
	pid_t pid;
	int lockfd;

	pid = getdaemonpid();
	if (kill(pid, SIGTERM) < 0 && errno != ESRCH)
		die("Failed to stop the running daemon:");

	/* Block until the old daemon's lock is released, so our own
	 * lockpidfile() below doesn't race it and fail. */
	getpidfilepath(path, sizeof(path));
	lockfd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (lockfd >= 0) {
		flock(lockfd, LOCK_EX);
		close(lockfd);
	}

	len = readlink("/proc/self/exe", self, sizeof(self) - 1);
	if (len < 0)
		die("Failed to resolve executable path:");
	self[len] = '\0';

	pid = fork();
	if (pid < 0) {
		die("Failed to fork:");
	} else if (pid == 0) {
		setsid();
		execl(self, "dwmblocks", (char*)NULL);
		_exit(EXIT_FAILURE);
	}
}

void
cmdupdateall(void)
{
	if (kill(getdaemonpid(), SIGUSR1) < 0)
		die("Failed to signal the daemon:");
}

void
cmdupdateblock(const char* name)
{
	int sig = getblocksignal(name);

	if (sig < 0)
		die("Unknown block '%s'.", name);
	if (sig == 0)
		die("Block '%s' has no update signal assigned.", name);
	if (kill(getdaemonpid(), SIGRTMIN + sig) < 0)
		die("Failed to signal block '%s':", name);
}

void
die(const char* fmt, ...)
{
	va_list ap;
	int saved_errno = errno;

	fprintf(stderr, "%s: ", program_name);

	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);

	if (fmt[0] && fmt[strlen(fmt) - 1] == ':')
		fprintf(stderr, " %s", strerror(saved_errno));
	fputc('\n', stderr);

	exit(1);
}

void
execblock(int i, const char* button)
{
	pid_t pid;

	/* A plain update (no button, or "0" from pkill/--update) would start a
	 * second copy; the running one already reports every change. */
	if (blocks[i].persist && (!button || !strcmp(button, "0")))
		return;
	if (execlock & (1u << i))
		return;
	execlock |= 1u << i;

	pid = fork();
	if (pid < 0) {
		/* Nothing else clears this bit; without it, a failed fork()
		 * disables the block until the daemon restarts. */
		execlock &= ~(1u << i);
		warn("execblock: fork() failed for block %d:", i);
	} else if (pid == 0) {
		close(pipes[i][0]);
		dup2(pipes[i][1], STDOUT_FILENO);
		close(pipes[i][1]);

		if (button)
			setenv("BLOCK_BUTTON", button, 1);
		exportcolours();
		execl("/bin/sh", "sh", "-c", blocks[i].command, (char*)NULL);
		exit(EXIT_SUCCESS);
	}
}

void
execblocks(unsigned int time)
{
	for (int i = 0; i < LENGTH(blocks); i++)
		if (time == 0 || (blocks[i].interval != 0 && time % blocks[i].interval == 0))
			execblock(i, NULL);
}

static void
exportcolours(void)
{
	char name[ESCLENGTH];

	for (int i = 0; i < LENGTH(colours); i++) {
		int n = snprintf(name, sizeof(name), "BLOCK_CLR_%s", colours[i].class);

		if (n < 0 || (size_t)n >= sizeof(name))
			continue;
		for (char* p = name; *p; p++)
			*p = (char)toupper((unsigned char)*p);

		if (hexes[i][0])
			setenv(name, hexes[i], 1);
		else
			unsetenv(name);
	}
}

static int
findcolour(const char* class)
{
	for (int i = 0; i < LENGTH(colours); i++)
		if (!strcmp(class, colours[i].class))
			return i;
	return -1;
}

unsigned int
gcd(unsigned int a, unsigned int b)
{
	unsigned int temp;
	while (b > 0) {
		temp = a % b;
		a = b;
		b = temp;
	}
	return a;
}

const char*
get_name(void)
{
	return program_name;
}

int
getblocksignal(const char* name)
{
	for (int i = 0; i < LENGTH(blocks); i++)
		if (!strcmp(name, blocknames[i]))
			return (int)blocks[i].signal;
	return -1;
}

pid_t
getdaemonpid(void)
{
	char path[PATH_MAX];
	FILE* fp;
	int fd;
	long pid;

	getpidfilepath(path, sizeof(path));

	fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		die("Failed to open pidfile '%s' (is the daemon running?):", path);

	fp = fdopen(fd, "r");
	if (!fp) {
		close(fd);
		die("Failed to open pidfile '%s':", path);
	}

	if (fscanf(fp, "%ld", &pid) != 1) {
		fclose(fp);
		die("Failed to read pid from pidfile '%s'.", path);
	}
	fclose(fp);

	if (pid <= 0)
		die("Invalid pid in pidfile '%s'.", path);

	return (pid_t)pid;
}

void
getpidfilepath(char* buf, size_t len)
{
	const char* runtimedir = getenv("XDG_RUNTIME_DIR");

	if (runtimedir && *runtimedir)
		snprintf(buf, len, "%s/dwmblocks.lock", runtimedir);
	else
		snprintf(buf, len, "/tmp/dwmblocks.lock");
}

int
getstatus(char* str, char* strold)
{
	strcpy(strold, str);
	str[0] = '\0';

	for (int i = 0; i < LENGTH(blocks); i++) {
		if (LEADING_DELIMITER) {
			if (strlen(outputs[i]))
				strcat(str, DELIMITER);
		} else {
			if (strlen(str) && strlen(outputs[i]))
				strcat(str, DELIMITER);
		}
		strcat(str, outputs[i]);
	}
	if (*str)
		strcat(str, STATUS_SUFFIX);
	return strcmp(str, strold);
}

void
initblocknames(void)
{
	char temp[CMDLENGTH];
	const char* src;
	char* ptr;

	for (int i = 0; i < LENGTH(blocks); i++) {
		src = strrchr(blocks[i].command, '/');
		src = src ? src + 1 : blocks[i].command;
		strcpy(temp, src);
		if ((ptr = strrchr(temp, '"')) != NULL)
			*ptr = '\0';

		if ((ptr = strchr(temp, '"')) == NULL)
			ptr = temp;
		else
			ptr++;
		strcpy(blocknames[i], ptr);
	}
}

void
initialize(void)
{
	epollfd = epoll_create1(EPOLL_CLOEXEC);
	event.events = EPOLLIN;

	for (int i = 0; i < LENGTH(blocks); i++) {
		pipe2(pipes[i], O_CLOEXEC);
		event.data.u32 = (uint32_t)i;
		epoll_ctl(epollfd, EPOLL_CTL_ADD, pipes[i][0], &event);

		if(blocks[i].interval) {
			maxinterval = MAX(blocks[i].interval, maxinterval);
			timertick = gcd(blocks[i].interval, timertick);
		}
	}

	setupsignals();

	loadresources();
	XSelectInput(dpy, root, PropertyChangeMask);
	event.data.u32 = (uint32_t)LENGTH(blocks) + 1;
	epoll_ctl(epollfd, EPOLL_CTL_ADD, ConnectionNumber(dpy), &event);

	timerFD = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
	event.data.u32 = (uint32_t)LENGTH(blocks) + 2;
	epoll_ctl(epollfd, EPOLL_CTL_ADD, timerFD, &event);

	for (int i = 0; i < LENGTH(blocks); i++) {
		pfds[i] = -1;
		if (blocks[i].persist)
			spawnpersist(i);
	}

	raise(SIGALRM);
}

static int
ishexcolour(const char* s)
{
	if (!s || s[0] != '#' || strlen(s) != HEXLENGTH - 1)
		return 0;
	for (int i = 1; i < HEXLENGTH - 1; i++)
		if (!isxdigit((unsigned char)s[i]))
			return 0;
	return 1;
}

/* Read the RESOURCE_MANAGER property itself: XResourceManagerString() is a
 * snapshot from XOpenDisplay() and never sees a later xrdb. */
static void
loadresources(void)
{
	char name[CMDLENGTH + sizeof(XRES_PREFIX) + 8];
	unsigned char* prop = NULL;
	unsigned long nitems, after;
	XrmDatabase db = NULL;
	XrmValue val;
	Atom type;
	char* rtype;
	int format;

	for (int i = 0; i < LENGTH(colours); i++) {
		hexes[i][0] = '\0';
		if (ishexcolour(colours[i].hex))
			memcpy(hexes[i], colours[i].hex, HEXLENGTH);
	}
	for (int i = 0; i < LENGTH(blocks); i++)
		icons[i] = blocks[i].icons ? 1 : 0;

	if (XGetWindowProperty(dpy, root, XA_RESOURCE_MANAGER, 0, LONG_MAX / 4, False,
	                       XA_STRING, &type, &format, &nitems, &after, &prop) != Success
	    || !prop)
		return;

	XrmInitialize();
	db = XrmGetStringDatabase((char*)prop);
	XFree(prop);
	if (!db)
		return;

	for (int i = 0; i < LENGTH(colours); i++) {
		int w = snprintf(name, sizeof(name), XRES_PREFIX "clr_%s", colours[i].class);
		if (w > 0 && (size_t)w < sizeof(name) && XrmGetResource(db, name, name, &rtype, &val) && ishexcolour(val.addr))
			memcpy(hexes[i], val.addr, HEXLENGTH);
	}
	for (int i = 0; i < LENGTH(blocks); i++) {
		int w = snprintf(name, sizeof(name), XRES_PREFIX "icon_%s", blocknames[i]);
		if (w > 0 && (size_t)w < sizeof(name) && XrmGetResource(db, name, name, &rtype, &val) && val.addr
		    && (!strcmp(val.addr, "0") || !strcmp(val.addr, "1")))
			icons[i] = val.addr[0] == '1';
	}

	XrmDestroyDatabase(db);
}

void
lockpidfile(void)
{
	char pidstr[16];
	int len;

	getpidfilepath(pidfilepath, sizeof(pidfilepath));

	pidfd = open(pidfilepath, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0644);
	if (pidfd < 0)
		die("Failed to open pidfile '%s':", pidfilepath);

	if (flock(pidfd, LOCK_EX | LOCK_NB) < 0) {
		if (errno == EWOULDBLOCK)
			die("Another instance is already running.");
		else
			die("Failed to lock pidfile '%s':", pidfilepath);
	}

	len = snprintf(pidstr, sizeof(pidstr), "%d\n", getpid());
	if (ftruncate(pidfd, 0) < 0 || write(pidfd, pidstr, (size_t)len) < 0)
		die("Failed to write pidfile '%s':", pidfilepath);
}

static int
options_parse(Options* o, const int argc, char* argv[])
{
	int nactions = 0;
	int opt;

	o->action = ACT_DAEMON;
	o->blockname = NULL;

	struct option longopts[] = {
		{ "all",     no_argument,       0, OPT_ALL     },
		{ "restart", no_argument,       0, OPT_RESTART },
		{ "list",    no_argument,       0, OPT_LIST    },
		{ "update",  required_argument, 0, OPT_UPDATE  },
		{ "help",    no_argument,       0, OPT_HELP    },
		{ "version", no_argument,       0, OPT_VERSION },
		{ 0,         0,                 0, 0           },
	};

	while ((opt = getopt_long(argc, argv, "", longopts, NULL)) != -1) {
		switch (opt) {
		case OPT_ALL:
			nactions++;
			o->action = ACT_ALL;
			break;

		case OPT_RESTART:
			nactions++;
			o->action = ACT_RESTART;
			break;

		case OPT_LIST:
			nactions++;
			o->action = ACT_LIST;
			break;

		case OPT_UPDATE:
			nactions++;
			o->action = ACT_UPDATE;
			o->blockname = optarg;
			break;

		case OPT_HELP:
			usage();
			exit(0);

		case OPT_VERSION:
			puts("dwmblocks-" VERSION);
			exit(0);

		default:
			fputc('\n', stderr);
			usage();
			exit(1);
		}
	}

	if (optind < argc)
		die("unexpected argument \"%s\"", argv[optind]);

	if (nactions > 1)
		die("only one action may be given.");

	return 0;
}

/*
 * Block output is one line of JSON, a Waybar custom module with two extra
 * keys: {"text": .., "class": .., "rich": .., "plain": ..}. "rich" is the
 * block's icon form and "plain" its ASCII one; a script that prints only
 * Waybar's keys is shown by its "text". A line may also be an array of
 * such objects, one coloured segment each. The parser works in place on
 * the line: strings are unescaped where they stand (an escape is never
 * shorter than what it decodes to) and Segment points into the buffer.
 * Every other key ("alt", "tooltip", "percentage", ..) is skipped: in
 * Waybar's convention "alt" is a state key, not text to show.
 */

static void
skipspace(char** p)
{
	while (**p == ' ' || **p == '\t' || **p == '\n' || **p == '\r')
		(*p)++;
}

static int
hexval(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

/* Reads four hex digits at 'p'. Returns -1 if they aren't. */
static long
hex4(const char* p)
{
	long v = 0;

	for (int i = 0; i < 4; i++) {
		int h = hexval(p[i]);
		if (h < 0)
			return -1;
		v = v * 16 + h;
	}
	return v;
}

/* Writes code point 'cp' as UTF-8 at 'out'. Returns the bytes written. */
static int
utf8put(char* out, long cp)
{
	if (cp < 0x80) {
		out[0] = (char)cp;
		return 1;
	}
	if (cp < 0x800) {
		out[0] = (char)(0xC0 | (cp >> 6));
		out[1] = (char)(0x80 | (cp & 0x3F));
		return 2;
	}
	if (cp < 0x10000) {
		out[0] = (char)(0xE0 | (cp >> 12));
		out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
		out[2] = (char)(0x80 | (cp & 0x3F));
		return 3;
	}
	out[0] = (char)(0xF0 | (cp >> 18));
	out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
	out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
	out[3] = (char)(0x80 | (cp & 0x3F));
	return 4;
}

/*
 * Decodes the string starting at the opening quote '*p' in place and
 * returns it; *p is left past the closing quote. NULL on malformed input.
 */
static char*
jsonstring(char** p)
{
	char* in = *p + 1;
	char* out = in;
	char* start = in;

	for (;;) {
		char c = *in++;

		if (c == '\0')
			return NULL;
		if (c == '"')
			break;
		if (c != '\\') {
			/* Control characters would break the status line. */
			*out++ = (unsigned char)c < 0x20 ? ' ' : c;
			continue;
		}

		switch ((c = *in++)) {
		case '"': case '\\': case '/':
			*out++ = c;
			break;
		case 'b': case 'f': case 'n': case 'r': case 't':
			*out++ = ' ';
			break;
		case 'u': {
			long cp = hex4(in);

			if (cp < 0)
				return NULL;
			in += 4;
			/* A surrogate pair encodes one code point above U+FFFF. */
			if (cp >= 0xD800 && cp <= 0xDBFF && in[0] == '\\' && in[1] == 'u') {
				long lo = hex4(in + 2);

				if (lo >= 0xDC00 && lo <= 0xDFFF) {
					cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
					in += 6;
				}
			}
			if (cp < 0x20 || (cp >= 0xD800 && cp <= 0xDFFF))
				cp = ' ';
			out += utf8put(out, cp);
			break;
		}
		default:
			return NULL;
		}
	}

	*out = '\0';
	*p = in;
	return start;
}

/* Skips any JSON value. Returns -1 on malformed input. */
static int
skipvalue(char** p, int depth)
{
	char close;

	skipspace(p);

	if (**p == '"')
		return jsonstring(p) ? 0 : -1;

	if (**p != '{' && **p != '[') {
		/* Number, true, false or null. */
		char* start = *p;

		while (**p && !strchr(",}] \t\r\n", **p))
			(*p)++;
		return *p > start ? 0 : -1;
	}

	if (depth > 8)
		return -1;

	close = **p == '{' ? '}' : ']';
	(*p)++;
	skipspace(p);
	if (**p == close) {
		(*p)++;
		return 0;
	}

	for (;;) {
		if (close == '}') {
			skipspace(p);
			if (**p != '"' || !jsonstring(p))
				return -1;
			skipspace(p);
			if (*(*p)++ != ':')
				return -1;
		}
		if (skipvalue(p, depth + 1) < 0)
			return -1;
		skipspace(p);
		if (**p == close) {
			(*p)++;
			return 0;
		}
		if (*(*p)++ != ',')
			return -1;
	}
}

/*
 * Parses one object into 'seg'. "class" may be a string or, as Waybar
 * allows, an array of strings; the first one names the colour.
 */
static int
parseobject(char** p, Segment* seg)
{
	*seg = (Segment){ NULL, NULL, NULL, NULL };

	skipspace(p);
	if (*(*p)++ != '{')
		return -1;
	skipspace(p);
	if (**p == '}') {
		(*p)++;
		return 0;
	}

	for (;;) {
		const char** slot = NULL;
		char* key;

		skipspace(p);
		if (**p != '"' || !(key = jsonstring(p)))
			return -1;
		skipspace(p);
		if (*(*p)++ != ':')
			return -1;
		skipspace(p);

		if (!strcmp(key, "text"))
			slot = &seg->text;
		else if (!strcmp(key, "rich"))
			slot = &seg->rich;
		else if (!strcmp(key, "plain"))
			slot = &seg->plain;
		else if (!strcmp(key, "class"))
			slot = &seg->class;

		if (slot && **p == '"') {
			if (!(*slot = jsonstring(p)))
				return -1;
		} else if (slot == &seg->class && **p == '[') {
			/* Decoding writes into the buffer, so walk the array once. */
			(*p)++;
			skipspace(p);
			while (**p != ']') {
				if (**p == '"') {
					char* cls = jsonstring(p);

					if (!cls)
						return -1;
					if (!seg->class)
						seg->class = cls;
				} else if (skipvalue(p, 1) < 0) {
					return -1;
				}
				skipspace(p);
				if (**p == ',') {
					(*p)++;
					skipspace(p);
				} else if (**p != ']') {
					return -1;
				}
			}
			(*p)++;
		} else if (skipvalue(p, 0) < 0) {
			return -1;
		}

		skipspace(p);
		if (**p == '}') {
			(*p)++;
			return 0;
		}
		if (*(*p)++ != ',')
			return -1;
	}
}

/*
 * Splits a block's line into segments. Returns their number, or -1 for a
 * line that isn't JSON at all, so it is shown as plain text.
 */
static int
parsesegments(char* line, Segment* segs)
{
	char* p = line;
	int n = 0;

	skipspace(&p);

	if (*p == '{')
		return parseobject(&p, &segs[0]) < 0 ? -1 : 1;

	if (*p != '[')
		return -1;

	p++;
	skipspace(&p);
	if (*p == ']')
		return 0;

	for (;;) {
		Segment s;

		if (parseobject(&p, &s) < 0)
			return -1;
		if (n < MAXSEGMENTS)
			segs[n++] = s;
		skipspace(&p);
		if (*p == ']')
			return n;
		if (*p++ != ',')
			return -1;
	}
}

/* Monotonic milliseconds. */
static long long
now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void
persistdied(int i)
{
	epoll_ctl(epollfd, EPOLL_CTL_DEL, pfds[i], NULL);
	close(pfds[i]);
	pfds[i] = -1;
	kill(-ppids[i], SIGTERM);

	raws[i][0] = '\0';
	renderblock(i);

	if (now() - pstarts[i] >= STABLETIME * 1000LL || !pbackoffs[i])
		pbackoffs[i] = 1;
	else
		pbackoffs[i] = pbackoffs[i] * 2 > BACKOFFMAX ? BACKOFFMAX : pbackoffs[i] * 2;

	warn("block '%s' exited, restarting in %us.", blocknames[i], pbackoffs[i]);
	pdeadlines[i] = now() + pbackoffs[i] * 1000LL;
	persisttimer();
}

static void
persistrestart(void)
{
	uint64_t expirations;
	long long t = now();

	if (read(timerFD, &expirations, sizeof(expirations)) < 0 && errno == EAGAIN)
		return;

	for (int i = 0; i < LENGTH(blocks); i++) {
		if (pdeadlines[i] && pdeadlines[i] <= t) {
			pdeadlines[i] = 0;
			spawnpersist(i);
		}
	}
	persisttimer();
}

/* Arms the timer for the earliest pending restart, or disarms it. */
static void
persisttimer(void)
{
	struct itimerspec its = {0};
	long long next = 0;

	for (int i = 0; i < LENGTH(blocks); i++)
		if (pdeadlines[i] && (!next || pdeadlines[i] < next))
			next = pdeadlines[i];

	its.it_value.tv_sec = (time_t)(next / 1000);
	its.it_value.tv_nsec = (long)(next % 1000) * 1000000;

	timerfd_settime(timerFD, TFD_TIMER_ABSTIME, &its, NULL);
}

/* Keeps the last complete line; a partial one waits for the next read. */
static void
readpersist(int i)
{
	ssize_t n;
	int got = 0;

	while ((n = read(pfds[i], pbufs[i] + plens[i], RAWLENGTH - 1 - plens[i])) > 0) {
		char* nl;

		plens[i] += (size_t)n;
		while ((nl = memchr(pbufs[i], '\n', plens[i]))) {
			size_t len = (size_t)(nl - pbufs[i]);

			memcpy(raws[i], pbufs[i], len);
			raws[i][len] = '\0';
			plens[i] -= len + 1;
			memmove(pbufs[i], nl + 1, plens[i]);
			got = 1;
		}
		if (plens[i] == RAWLENGTH - 1)
			plens[i] = 0;
	}

	if (got)
		renderblock(i);
	if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR))
		persistdied(i);
}

static void
renderblock(int i)
{
	Segment segs[MAXSEGMENTS];
	char line[RAWLENGTH];
	const char* text[MAXSEGMENTS];
	char* out = outputs[i];
	size_t room = sizeof(outputs[i]);
	int count = 0, last = -1, n;

	if (CLICKABLE_BLOCKS && raws[i][0] && blocks[i].signal > 0) {
		*out++ = (char)blocks[i].signal;
		room--;
	}
	*out = '\0';

	memcpy(line, raws[i], sizeof(line));
	n = parsesegments(line, segs);

	if (n < 0) {
		size_t len;

		/* The parser may have written into 'line' before giving up. */
		memcpy(line, raws[i], sizeof(line));
		len = strlen(line);
		if (TRIM_TRAILING_SPACES)
			while (len && line[len - 1] == ' ')
				len--;
		appendtext(&out, &room, line, len, &count);
		goto done;
	}

	for (int j = 0; j < n; j++) {
		const char* rich = segs[j].rich ? segs[j].rich : segs[j].text;
		const char* plain = segs[j].plain ? segs[j].plain : rich;

		text[j] = icons[i] ? rich : plain;
		if (text[j] && *text[j])
			last = j;
	}

	for (int j = 0; j <= last && count < CMDLENGTH; j++) {
		const char* hex = "";
		size_t len;

		if (!text[j] || !*text[j])
			continue;

		if (segs[j].class) {
			int c = findcolour(segs[j].class);
			if (c >= 0) {
				hex = hexes[c];
			} else if (!(classwarned & (1u << i))) {
				classwarned |= 1u << i;
				warn("block '%s': unknown colour class '%s'.", blocknames[i], segs[j].class);
			}
		}

		len = strlen(text[j]);
		if (TRIM_TRAILING_SPACES && j == last)
			while (len && text[j][len - 1] == ' ')
				len--;

		if (*hex) {
			int w = snprintf(out, room, CLR_FMT, hex);
			if (w > 0 && (size_t)w < room) {
				out += w;
				room -= (size_t)w;
			}
		}
		appendtext(&out, &room, text[j], len, &count);
		if (*hex && strlen(CLR_NRM) < room) {
			strcpy(out, CLR_NRM);
			out += strlen(CLR_NRM);
			room -= strlen(CLR_NRM);
		}
	}

done:
	/* Nothing visible: drop the click byte too, so no delimiter is drawn. */
	if (count == 0)
		outputs[i][0] = '\0';
}

void
set_name(const char* name)
{
	program_name = name;
}

void
setroot(void)
{
	if (!getstatus(statusbar[0], statusbar[1]))
		return;

	XStoreName(dpy, root, statusbar[0]);
	XFlush(dpy);
}

void
setupsignals(void)
{
	signal(SIGINT, termhandler);
	signal(SIGTERM, termhandler);

	sigset_t handledsignals;
	sigemptyset(&handledsignals);
	sigaddset(&handledsignals, SIGUSR1);
	sigaddset(&handledsignals, SIGALRM);

	for (int i = 0; i < LENGTH(blocks); i++)
		if (blocks[i].signal > 0)
			sigaddset(&handledsignals, SIGRTMIN + (int)blocks[i].signal);

	signalFD = signalfd(-1, &handledsignals, SFD_CLOEXEC);
	event.data.u32 = (uint32_t)LENGTH(blocks);
	epoll_ctl(epollfd, EPOLL_CTL_ADD, signalFD, &event);

	for (int i = SIGRTMIN; i <= SIGRTMAX; i++)
		sigaddset(&handledsignals, i);
	sigprocmask(SIG_BLOCK, &handledsignals, NULL);

	/* Avoid zombie subprocesses */
	struct sigaction sa;
	sa.sa_handler = SIG_DFL;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = SA_NOCLDWAIT;
	sigaction(SIGCHLD, &sa, 0);
}

int
setupX(void)
{
	dpy = XOpenDisplay(NULL);
	if (!dpy)
		return 0;

	screen = DefaultScreen(dpy);
	root = RootWindow(dpy, screen);
	return 1;
}

void
signalhandler(void)
{
	struct signalfd_siginfo info;
	read(signalFD, &info, sizeof(info));
	unsigned int signal = info.ssi_signo;

	switch (signal) {
	case SIGALRM:
		alarm(timertick);
		execblocks(timer);
		timer = (timer + timertick - 1) % maxinterval + 1;
		return;
	case SIGUSR1:
		execblocks(0);
		return;
	}

	for (int j = 0; j < LENGTH(blocks); j++) {
		if (blocks[j].signal == signal - (unsigned int)SIGRTMIN) {
			char button[] = {(char)(('0' + info.ssi_int) & 0xff), 0};
			execblock(j, button);
			break;
		}
	}
}

static void
spawnpersist(int i)
{
	char cmd[RAWLENGTH];
	int fds[2];
	pid_t pid;

	plens[i] = 0;
	pstarts[i] = now();

	if (pipe2(fds, O_CLOEXEC) < 0) {
		warn("spawnpersist: pipe2() failed for block '%s':", blocknames[i]);
		pdeadlines[i] = now() + BACKOFFMAX * 1000LL;
		persisttimer();
		return;
	}

	pid = fork();
	if (pid < 0) {
		warn("spawnpersist: fork() failed for block '%s':", blocknames[i]);
		closepipe(fds);
		pdeadlines[i] = now() + BACKOFFMAX * 1000LL;
		persisttimer();
		return;
	} else if (pid == 0) {
		sigset_t none;

		setpgid(0, 0);
		/* "exec" so the death signal lands on the block, not on sh. */
		prctl(PR_SET_PDEATHSIG, SIGTERM);
		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);

		dup2(fds[1], STDOUT_FILENO);
		setenv("BLOCK_PERSIST", "1", 1);
		exportcolours();
		snprintf(cmd, sizeof(cmd), "exec %s", blocks[i].command);
		execl("/bin/sh", "sh", "-c", cmd, (char*)NULL);
		_exit(EXIT_FAILURE);
	}

	setpgid(pid, pid);
	close(fds[1]);
	fcntl(fds[0], F_SETFL, O_NONBLOCK);
	pfds[i] = fds[0];
	ppids[i] = pid;

	event.data.u32 = PERSISTID(i);
	epoll_ctl(epollfd, EPOLL_CTL_ADD, fds[0], &event);
}

void
statusloop(void)
{
	struct epoll_event events[2 * LENGTH(blocks) + 3];

	while (proccesscontinue) {
		int eventCount = epoll_wait(epollfd, events, LENGTH(events), -1);
		for (int i = 0; i < eventCount; i++) {
			unsigned short id = (unsigned short)events[i].data.u32;
			if (id < LENGTH(blocks))
				updateblock(id);
			else if (id == LENGTH(blocks))
				signalhandler();
			else if (id == LENGTH(blocks) + 2)
				persistrestart();
			else if (id >= LENGTH(blocks) + 3)
				readpersist(id - LENGTH(blocks) - 3);
		}

		/* Every pass, not only on fd wakeups: Xlib may already hold
		 * events in its queue that epoll will never report. */
		xevents();

		if (eventCount != -1)
			writestatus();
	}
}

void
termhandler(int signum)
{
	(void)signum;
	proccesscontinue = 0;
}

void
termination(void)
{
	for (int i = 0; i < LENGTH(blocks); i++) {
		if (pfds[i] < 0)
			continue;
		kill(-ppids[i], SIGTERM);
		close(pfds[i]);
	}
	if (timerFD >= 0)
		close(timerFD);
	XCloseDisplay(dpy);
	close(epollfd);
	close(signalFD);
	for (int i = 0; i < LENGTH(pipes); i++)
		closepipe(pipes[i]);

	close(pidfd);
	unlink(pidfilepath);
}

void
updateblock(int i)
{
	char* raw = raws[i];
	ssize_t bytesread;
	char* nl;

	if (blocks[i].persist) {
		char discard[RAWLENGTH];

		if (read(pipes[i][0], discard, sizeof(discard)) < 0)
			warn("updateblock: read() failed for block '%s':", blocknames[i]);
		execlock &= ~(1u << i);
		return;
	}

	bytesread = read(pipes[i][0], raw, RAWLENGTH - 1);

	if (bytesread < 0)
		bytesread = 0;
	raw[bytesread] = '\0';

	if ((nl = strchr(raw, '\n'))) {
		*nl = '\0';
	} else if (bytesread == RAWLENGTH - 1) {
		char ch = 0;
		while (ch != '\n' && read(pipes[i][0], &ch, 1) == 1)
			;
	}

	renderblock(i);
	execlock &= ~(1u << i);
}

static void
usage(void)
{
	printf("usage: %s [options]\n%s", get_name(),
	      "\tOptions:\n"
	      "\t\t[--help][--version]\n"
	      "\t\t[--all][--restart][--list]\n"
	      "\t\t[--update block]\n"
	      "\n"
	      "\t--help              Print this message and exit\n"
	      "\t--version           Print version and exit\n"
	      "\t--all               Update all blocks\n"
	      "\t--restart           Restart the daemon\n"
	      "\t--list              List the configured block names\n"
	      "\t--update block      Update the named block\n");
}

void
validateblocks(void)
{
	for (int i = 0; i < LENGTH(blocks); i++) {
		for (int j = i + 1; j < LENGTH(blocks); j++) {
			if (blocks[i].signal != 0 && blocks[i].signal == blocks[j].signal)
				die("config.h: blocks '%s' and '%s' share update signal %u.",
				    blocknames[i], blocknames[j], blocks[i].signal);
			if (!strcmp(blocknames[i], blocknames[j]))
				die("config.h: blocks '%s' and '%s' resolve to the same name.",
				    blocknames[i], blocknames[j]);
		}
	}
}

void
warn(const char* fmt, ...)
{
	va_list ap;
	int saved_errno = errno;

	fprintf(stderr, "%s: ", program_name);

	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);

	if (fmt[0] && fmt[strlen(fmt) - 1] == ':')
		fprintf(stderr, " %s", strerror(saved_errno));
	fputc('\n', stderr);
}

static void
xevents(void)
{
	XEvent ev;
	int reload = 0;

	while (XPending(dpy)) {
		XNextEvent(dpy, &ev);
		if (ev.type == PropertyNotify && ev.xproperty.atom == XA_RESOURCE_MANAGER)
			reload = 1;
	}

	if (!reload)
		return;

	loadresources();
	for (int i = 0; i < LENGTH(blocks); i++)
		renderblock(i);
}

int
main(int argc, char* argv[])
{
	Options opt;
	const char* prog;

	prog = strrchr(argv[0], '/');
	set_name(prog ? prog + 1 : argv[0]);

	options_parse(&opt, argc, argv);

	initblocknames();
	validateblocks();

	switch (opt.action) {
	case ACT_DAEMON:
		lockpidfile();

		if (!setupX()) {
			unlink(pidfilepath);
			die("Failed to open display.");
		}

		initialize();
		statusloop();
		termination();
		break;

	case ACT_ALL:
		cmdupdateall();
		break;

	case ACT_RESTART:
		cmdrestart();
		break;

	case ACT_LIST:
		cmdlist();
		break;

	case ACT_UPDATE:
		cmdupdateblock(opt.blockname);
		break;
	}

	return 0;
}
