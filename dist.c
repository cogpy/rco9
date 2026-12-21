/* dist.c: Plan 9-style distributed OS commands for Unix rc
 *
 * Implements the following Plan 9-inspired builtins:
 *
 *   bind [-abc] from to          - bind/overlay directories (namespace)
 *   mount [-abcn] [-s spec] addr mp - mount a remote or 9P filesystem
 *   unmount [from] mountpoint    - remove a namespace binding or mount
 *   ns [-r]                      - display current namespace
 *   cpu [-h host] [-u user] [-A] cmd - execute command on remote host
 *   import [-abc] host path [mp] - import remote file tree
 *   srv [-r] [name [cmd ...]]    - manage named services
 *   rfork [nNeEsfFm]             - Plan 9 rfork flags on the shell
 *   addns from to                - add a namespace entry (union append)
 *
 * Plan 9 from Bell Labs was a distributed operating system where
 * per-process namespaces, the 9P protocol, and everything-is-a-file
 * semantics allowed transparent distributed computing. These commands
 * bring that philosophy to Unix, using SSH and FUSE as transport.
 *
 * The bind table is the shell's own namespace: it is inherited by
 * subshells, and `ns -r` prints it as a script that rebuilds it.
 * rc resolves names through it for cd and for finding commands (and
 * bind/mount/unmount evaluate their own arguments in it), walking
 * unions as Plan 9 does; see Path Resolution below. The kernel does
 * not see it, so the arguments of external programs (ls /n/x) still
 * name the Unix file tree; mount and import make real (FUSE/kernel)
 * mounts, which everything sees.
 *
 * Remember that rc runs a builtin in a subshell when it has a
 * redirection, so `bind a b >[2]/dev/null` changes nothing.
 */

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE	/* unshare(2) */
#endif

#include "rc.h"

#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>

#ifdef __linux__
#include <sched.h>
#include <sys/mount.h>
#endif

#if RC_DIST

#include "dist.h"
#include "input.h"

/* ========== Namespace Bind Table ========== */

static Bind *bindtab[BIND_MAX];
static int nbinds = 0;
static int nactive = 0;	/* BK_BIND entries: resolution is on */
static bool nomnt = FALSE;	/* rfork m: no further mounts */

/*
   The logical current directory: the name cd was given, so relative
   paths keep walking unions (and .. is lexical, as in Plan 9). Valid
   only while "." is still the directory cd went to.
*/
static char *nsdot = NULL;
static dev_t dotdev;
static ino_t dotino;

static void ns_checkdot(void);

/* the mount points by identity, for the walk; rebuilt after changes */
static Bind **mpts = NULL;
static int nmpts = 0, mptscap = 0;
static bool mptsdirty = TRUE;

/* ========== Internal Helpers ========== */

/* hash a path to a bind table index */
static unsigned int pathhash(const char *s) {
	unsigned int h = 0;
	while (*s)
		h = h * 31 + (unsigned char)*s++;
	return h % BIND_MAX;
}

/*
   Canonical form of a path, ealloc'd. realpath() if it exists;
   otherwise realpath() of the parent plus the last element (so a
   mount point that was removed still matches, and /tmp/x matches
   /private/tmp/x on macOS); otherwise the string minus trailing slashes.
*/
static char *cleanpath(char *path) {
	char *r, *res, *slash, *dir, *base;
	size_t len;

	if (path == NULL || *path == '\0')
		path = ".";

	if ((r = realpath(path, NULL)) != NULL) {
		res = ecpy(r);
		free(r);
		return res;
	}

	res = ecpy(path);
	len = strlen(res);
	while (len > 1 && res[len - 1] == '/')
		res[--len] = '\0';

	slash = strrchr(res, '/');
	if (slash == res)
		return res;	/* "/name": already canonical */
	if (slash == NULL) {
		dir = ".";
		base = res;
	} else {
		*slash = '\0';
		dir = res;
		base = slash + 1;
	}
	if (!streq(base, ".") && !streq(base, "..") &&
	    (r = realpath(dir, NULL)) != NULL) {
		char *joined = mprint("%s/%s", streq(r, "/") ? "" : r, base);
		free(r);
		efree(res);
		return joined;
	}
	if (slash != NULL)
		*slash = '/';
	return res;
}

/* check if a directory exists */
static bool isdir(const char *path) {
	struct stat st;
	return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

/* ensure a directory exists, creating it if mode has BIND_CREATE */
static int ensuredir(const char *path, int mode) {
	if (isdir(path))
		return 0;
	if (mode & BIND_CREATE) {
		if (mkdir(path, 0755) == 0)
			return 0;
		if (errno == EEXIST)
			return 0;
	}
	return -1;
}

/*
   Close file descriptors above 2, except keep and (if keepinput) any
   descriptor rc is reading commands from. Enumerates the open fds when
   the system can list them, else walks up to a bounded maximum.
*/
static void closeallfds(int keep, bool keepinput) {
	DIR *d;
	struct dirent *e;
	int fd, dfd, *v = NULL;
	size_t n = 0, cap = 0;
	long max;

	if ((d = opendir("/proc/self/fd")) != NULL || (d = opendir("/dev/fd")) != NULL) {
		dfd = dirfd(d);
		while ((e = readdir(d)) != NULL) {
			if (e->d_name[0] < '0' || e->d_name[0] > '9')
				continue;
			fd = atoi(e->d_name);
			if (fd < 3 || fd == dfd)
				continue;
			if (n == cap)
				v = erealloc(v, (cap = cap ? 2 * cap : 32) * sizeof *v);
			v[n++] = fd;
		}
		closedir(d);
		while (n > 0) {
			fd = v[--n];
			if (fd != keep && !(keepinput && input_hasfd(fd)))
				close(fd);
		}
		efree(v);
		return;
	}

	max = sysconf(_SC_OPEN_MAX);
	if (max < 0 || max > 4096)
		max = 4096;
	for (fd = 3; fd < max; fd++)
		if (fd != keep && !(keepinput && input_hasfd(fd)))
			close(fd);
}

/* find the first bind entry for a given (canonical) mountpoint */
static Bind *find_bind(const char *to) {
	unsigned int h = pathhash(to);
	Bind *b;
	for (b = bindtab[h]; b != NULL; b = b->n)
		if (streq(b->to, (char *)to))
			return b;
	return NULL;
}

static void free_bind(Bind *b) {
	mptsdirty = TRUE;
	if (b->kind == BK_BIND)
		nactive--;
	efree(b->from);
	efree(b->to);
	efree(b);
}

/* record the identity of the directory at mount point to (it changes
   when something is mounted there) on every entry of its union */
static void restat(const char *to) {
	struct stat st;
	bool ok = stat(to, &st) == 0;
	Bind *e;

	mptsdirty = TRUE;
	for (e = bindtab[pathhash(to)]; e != NULL; e = e->n)
		if (streq(e->to, (char *)to)) {
			e->dev = ok ? st.st_dev : 0;
			e->ino = ok ? st.st_ino : 0;
		}
}

/* add a bind entry; from and to are copied */
static Bind *add_bind(const char *from, const char *to, int mode, int kind) {
	unsigned int h = pathhash(to);
	Bind *b, *existing;

	b = enew(Bind);
	b->from = ecpy((char *)from);
	b->to = ecpy((char *)to);
	b->mode = mode & (BIND_BEFORE | BIND_AFTER | BIND_REPLACE);
	b->kind = kind;
	b->n = NULL;

	existing = find_bind(to);
	if (existing != NULL && (mode & BIND_AFTER)) {
		/* after every entry in the chain, so after the union */
		Bind *p = existing;
		while (p->n != NULL)
			p = p->n;
		p->n = b;
	} else {
		if (existing != NULL && !(mode & BIND_BEFORE)) {
			/* replace: drop the old union at this mount point */
			Bind **pp = &bindtab[h];
			while (*pp != NULL) {
				if (streq((*pp)->to, (char *)to)) {
					Bind *old = *pp;
					*pp = old->n;
					free_bind(old);
					nbinds--;
				} else {
					pp = &(*pp)->n;
				}
			}
		}
		/* head of the chain is ahead of every entry for this mount point */
		b->n = bindtab[h];
		bindtab[h] = b;
	}
	nbinds++;
	if (kind == BK_BIND)
		nactive++;
	restat(to);
	ns_checkdot();
	return b;
}

/* does entry b match an unmount request? from may be NULL */
static bool bind_matches(Bind *b, const char *to, const char *from, const char *cfrom) {
	if (!streq(b->to, (char *)to))
		return FALSE;
	return from == NULL || streq(b->from, (char *)from) || streq(b->from, (char *)cfrom);
}

/* remove matching bind entries; returns how many were removed */
static int remove_bind(const char *to, const char *from, const char *cfrom) {
	unsigned int h = pathhash(to);
	Bind **pp = &bindtab[h];
	int found = 0;

	while (*pp != NULL) {
		Bind *b = *pp;
		if (bind_matches(b, to, from, cfrom)) {
			*pp = b->n;
			free_bind(b);
			nbinds--;
			found++;
			if (from != NULL)
				break; /* only remove the named binding */
		} else {
			pp = &(*pp)->n;
		}
	}
	ns_checkdot();
	return found;
}

/* ========== Path Resolution ========== */

/*
   Plan 9 resolves a name by walking it from the root one element at
   a time; at each directory that is a mount point, the next element
   is looked up in each member of the union in turn. Mount points are
   recognised by identity (device and inode), so a mount point is
   found however it is spelled. A union is its -b members, then the
   original directory unless a plain bind replaced it, then its -a
   members. With no binds, none of this runs.
*/

/* dir/name[0..len), nalloc'd */
static char *ns_join(char *dir, char *name, size_t len) {
	size_t dl = strlen(dir);
	char *r;

	if (dl == 1 && *dir == '/')
		dl = 0;
	r = nalloc(dl + len + 2);
	memcpy(r, dir, dl);
	r[dl] = '/';
	memcpy(r + dl + 1, name, len);
	r[dl + 1 + len] = '\0';
	return r;
}

/* remove . and .. lexically from an absolute path (Plan 9's cleanname) */
static char *ns_clean(char *path) {
	char *out = nalloc(strlen(path) + 2), *o = out, *s = path, *e;
	size_t len;

	*o = '\0';
	while (*s != '\0') {
		while (*s == '/')
			s++;
		for (e = s; *e != '\0' && *e != '/'; e++)
			;
		len = e - s;
		if (len == 0 || (len == 1 && *s == '.'))
			;
		else if (len == 2 && s[0] == '.' && s[1] == '.') {
			while (o > out && *--o != '/')
				;
			*o = '\0';
		} else {
			*o++ = '/';
			memcpy(o, s, len);
			o += len;
			*o = '\0';
		}
		s = e;
	}
	if (o == out) {
		*o++ = '/';
		*o = '\0';
	}
	return out;
}

/* the logical current directory, else the physical one; NULL if unknown */
static char *ns_getdot(void) {
	struct stat st;
	size_t n;
	char *b;

	if (nsdot != NULL && stat(".", &st) == 0 && st.st_dev == dotdev && st.st_ino == dotino)
		return nsdot;
	for (n = 256; n <= 65536; n *= 2) {
		b = nalloc(n);
		if (getcwd(b, n) != NULL)
			return b;
		if (errno != ERANGE)
			break;
	}
	return NULL;
}

/* absolute, clean logical form of path; NULL if it cannot be made absolute */
static char *ns_abs(char *path) {
	char *dot;

	if (*path != '/') {
		if ((dot = ns_getdot()) == NULL)
			return NULL;
		path = nprint("%s/%s", dot, path);
	}
	return ns_clean(path);
}

/* the mount point whose directory has this identity, or NULL */
static Bind *ns_mountpoint(struct stat *st) {
	int i;
	Bind *b;

	if (mptsdirty) {
		nmpts = 0;
		for (i = 0; i < BIND_MAX; i++)
			for (b = bindtab[i]; b != NULL; b = b->n) {
				if (b->ino == 0)
					continue;
				if (nmpts == mptscap)
					mpts = erealloc(mpts, (mptscap = mptscap ? 2 * mptscap : 16) * sizeof *mpts);
				mpts[nmpts++] = b;
			}
		mptsdirty = FALSE;
	}
	for (i = 0; i < nmpts; i++)
		if (mpts[i]->ino == st->st_ino && mpts[i]->dev == st->st_dev)
			return mpts[i];
	return NULL;
}

/* the directories of the union at mount point to, in search order */
static char **ns_members(char *to, int *np) {
	unsigned int h = pathhash(to);
	bool orig = TRUE;
	int n = 1, k = 0;
	Bind *e;
	char **v;

	for (e = bindtab[h]; e != NULL; e = e->n)
		if (streq(e->to, to)) {
			n++;
			if (!(e->mode & (BIND_BEFORE | BIND_AFTER)))
				orig = FALSE;	/* replaced: the original is hidden */
		}
	v = nalloc(n * sizeof *v);
	for (e = bindtab[h]; e != NULL; e = e->n) {
		if (!streq(e->to, to))
			continue;
		if (orig && !(e->mode & BIND_BEFORE)) {
			v[k++] = to;
			orig = FALSE;
		}
		/* a kernel mount is seen at the mount point itself */
		v[k++] = e->kind == BK_BIND ? e->from : e->to;
	}
	if (orig)
		v[k++] = to;
	*np = k;
	return v;
}

/* where to look below directory node (stat st): its union, or itself */
static char **ns_below(char *node, struct stat *st, int *np) {
	Bind *m = ns_mountpoint(st);
	char **v;

	if (m != NULL)
		return ns_members(m->to, np);
	v = nalloc(sizeof *v);
	v[0] = node;
	*np = 1;
	return v;
}

/*
   Walk an absolute clean path; returns the physical name of the file
   it reaches (a mount point itself, not what is mounted there). A
   name not found in any member of a union is named in the first.
*/
static char *ns_walk(char *path) {
	char *node = "/", *s, *e, *p, **cand;
	struct stat st;
	int nc, i;

	if (stat(node, &st) < 0)
		return path;
	for (s = path; *s == '/'; s++)
		;
	while (*s != '\0') {
		for (e = s; *e != '\0' && *e != '/'; e++)
			;
		cand = ns_below(node, &st, &nc);
		for (p = NULL, i = 0; i < nc && p == NULL; i++) {
			p = ns_join(cand[i], s, e - s);
			if (stat(p, &st) != 0)
				p = NULL;
		}
		if (p == NULL)
			return ns_join(cand[0], s, strlen(s));
		node = p;
		for (s = e; *s == '/'; s++)
			;
	}
	return node;
}

/* what is reached at node: the first member of a union mounted there
   (that is a directory, if wantdir), else node */
static char *ns_down(char *node, bool wantdir) {
	struct stat st;
	char **cand;
	int nc, i;

	if (stat(node, &st) < 0)
		return node;
	cand = ns_below(node, &st, &nc);
	for (i = 0; i < nc; i++)
		if (stat(cand[i], &st) == 0 && (!wantdir || S_ISDIR(st.st_mode)))
			return cand[i];
	return cand[0];
}

/* the physical name of a mount point given by name (for bind, mount) */
static char *ns_node(char *path) {
	char *abs;

	if (nactive == 0 || (abs = ns_abs(path)) == NULL)
		return path;
	return ns_walk(abs);
}

/* drop the logical dot if the namespace no longer leads there */
static void ns_checkdot(void) {
	struct stat st;
	char *node, **cand;
	int nc, i;

	if (nsdot == NULL)
		return;
	if (nactive > 0) {
		node = ns_walk(nsdot);
		if (stat(node, &st) == 0) {
			cand = ns_below(node, &st, &nc);
			for (i = 0; i < nc; i++)
				if (stat(cand[i], &st) == 0 &&
				    st.st_dev == dotdev && st.st_ino == dotino)
					return;
		}
	}
	efree(nsdot);
	nsdot = NULL;
}

/* the file path names in the shell's namespace (nalloc'd, or path) */
extern char *ns_resolve(char *path) {
	char *abs;

	if (path == NULL || nactive == 0 || (abs = ns_abs(path)) == NULL)
		return path;
	return ns_down(ns_walk(abs), FALSE);
}

/* chdir through the namespace; remembers the name for relative paths */
extern int ns_chdir(char *path) {
	struct stat st;
	char *abs;

	if (nactive == 0 || (abs = ns_abs(path)) == NULL) {
		efree(nsdot);
		nsdot = NULL;
		return chdir(path);
	}
	if (chdir(ns_down(ns_walk(abs), TRUE)) < 0)
		return -1;
	efree(nsdot);
	nsdot = NULL;
	if (stat(".", &st) == 0) {
		nsdot = ecpy(abs);
		dotdev = st.st_dev;
		dotino = st.st_ino;
	}
	return 0;
}

/*
   Run an external command (found through $path, with rc's environment)
   and wait for it. Returns the wait status, or -1 if it could not be run.
   quiet sends the command's output to /dev/null.
*/
static int run_cmd(char **argv, bool quiet) {
	int stat;
	pid_t pid;
	char *path;

	if ((path = which(argv[0], !quiet)) == NULL)
		return -1;
	path = nprint("%s", path);	/* which() reuses its buffer */

	pid = rc_fork();
	if (pid == 0) {
		setsigdefaults(FALSE);
		if (quiet) {
			int fd = open("/dev/null", O_WRONLY);
			if (fd >= 0) {
				dup2(fd, 1);
				dup2(fd, 2);
				if (fd > 2)
					close(fd);
			}
		}
		rc_execve(path, argv, makeenv());
		uerror(argv[0]);
		_exit(127);
	}
	rc_wait4(pid, &stat, TRUE);
	return stat;
}

static bool cmd_ok(int stat) {
	return stat != -1 && WIFEXITED(stat) && WEXITSTATUS(stat) == 0;
}

/* tear down a real mount; kind BK_BIND means "unknown, try everything" */
static bool sysunmount(char *mp, int kind, bool quiet) {
	char *cmd[4];

#ifdef __linux__
	if (kind != BK_MOUNT) {
		cmd[0] = "fusermount";
		cmd[1] = "-u";
		cmd[2] = mp;
		cmd[3] = NULL;
		if (cmd_ok(run_cmd(cmd, TRUE)))
			return TRUE;
	}
#endif
	cmd[0] = "umount";
	cmd[1] = mp;
	cmd[2] = NULL;
	return cmd_ok(run_cmd(cmd, quiet));
}

/* rfork m forbids mounts */
static bool mount_allowed(char *cmd) {
	if (nomnt)
		fprint(2, RC "%s: mounts disallowed (rfork m)\n", cmd);
	return !nomnt;
}

/*
   Quote a word for a POSIX shell (the remote end of ssh). Words made of
   safe characters are left alone, so plain commands also read correctly
   to an rc login shell. Result is nalloc'd.
*/
static char *shquote(char *s) {
	static const char safe[] =
		"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
		"0123456789@%+=:,./-_";
	size_t n;
	char *p, *q, *r;

	if (*s != '\0' && s[strspn(s, safe)] == '\0')
		return s;
	for (n = 3, p = s; *p != '\0'; p++)
		n += (*p == '\'') ? 4 : 1;
	q = r = nalloc(n);
	*q++ = '\'';
	for (p = s; *p != '\0'; p++)
		if (*p == '\'') {
			memcpy(q, "'\\''", 4);
			q += 4;
		} else {
			*q++ = *p;
		}
	*q++ = '\'';
	*q = '\0';
	return r;
}

/* ========== bind [-abc] from to ========== */

/*
   Plan 9 bind overlays one directory onto another in the process's
   namespace. Unlike Unix mount, this is per-process and doesn't
   require privileges.

   -a  union mount: from appears after to (fallback)
   -b  union mount: from appears before to (priority)
   -c  create the mount point if it doesn't exist
   (default is replace)

   Both names are evaluated in the current namespace. The entry goes in
   the shell's bind table; $ns_bind_last records it. From then on cd and
   command lookup see from at to: cd /n/x, /n/x/prog, or prog found
   through a $path directory that is (or is under) a mount point.
*/

extern void b_bind(char **av) {
	int mode = BIND_REPLACE;
	char *from, *to, *rfrom, *rto;
	char *cfrom, *cto;
	struct stat st;

	for (++av; *av != NULL && **av == '-'; av++) {
		char *f = *av + 1;
		while (*f) {
			switch (*f++) {
			case 'a': mode = (mode & ~BIND_BEFORE) | BIND_AFTER; break;
			case 'b': mode = (mode & ~BIND_AFTER) | BIND_BEFORE; break;
			case 'c': mode |= BIND_CREATE; break;
			default:
				fprint(2, RC "bind: unknown flag -%c\n", f[-1]);
				set(FALSE);
				return;
			}
		}
	}
	if (av[0] == NULL || av[1] == NULL) {
		fprint(2, RC "usage: bind [-abc] from to\n");
		set(FALSE);
		return;
	}
	if (av[2] != NULL) {
		fprint(2, RC "bind: too many arguments\n");
		set(FALSE);
		return;
	}
	from = av[0];
	to = av[1];

	/* source must exist; it is looked up in the current namespace */
	if (stat(rfrom = ns_resolve(from), &st) != 0) {
		fprint(2, RC "bind: %s: %s\n", from, strerror(errno));
		set(FALSE);
		return;
	}

	/* mount point must exist (a file can be bound onto a file) */
	if (ensuredir(rto = ns_node(to), mode) != 0 && stat(rto, &st) != 0) {
		fprint(2, RC "bind: %s: %s\n", to, strerror(errno));
		set(FALSE);
		return;
	}

	cfrom = cleanpath(rfrom);
	cto = cleanpath(rto);
	add_bind(cfrom, cto, mode, BK_BIND);

	varassign("ns_bind_last", word(nprint("%s %s", cfrom, cto), NULL), FALSE);

	if (dashex)
		fprint(2, "bind %s%s %s\n",
		       (mode & BIND_BEFORE) ? "-b " :
		       (mode & BIND_AFTER)  ? "-a " : "",
		       cfrom, cto);

	efree(cfrom);
	efree(cto);
	set(TRUE);
}

/* ========== mount [-abcn] [-s spec] address mountpoint ========== */

/*
   Plan 9 mount attaches a 9P server to a point in the namespace.
   On Unix, we support:
   - host:/path via sshfs (spec is passed as an sshfs -o option)
   - anything else via mount(8) (spec is the filesystem type, -t)
*/

extern void b_mount(char **av) {
	int mode = BIND_REPLACE;
	char *spec = NULL;
	char *addr, *mountpoint, *cto;
	char *mountcmd[16];
	int argc = 0;

	for (++av; *av != NULL && **av == '-'; av++) {
		char *f = *av + 1;
		if (*f == 's' && f[1] == '\0') {
			spec = *++av;
			if (spec == NULL) {
				fprint(2, RC "mount: -s requires argument\n");
				set(FALSE);
				return;
			}
			continue;
		}
		while (*f) {
			switch (*f++) {
			case 'a': mode = (mode & ~BIND_BEFORE) | BIND_AFTER; break;
			case 'b': mode = (mode & ~BIND_AFTER) | BIND_BEFORE; break;
			case 'c': mode |= BIND_CREATE; break;
			case 'n': break; /* no-auth, ignored on Unix */
			default:
				fprint(2, RC "mount: unknown flag -%c\n", f[-1]);
				set(FALSE);
				return;
			}
		}
	}
	if (av[0] == NULL || av[1] == NULL || av[2] != NULL) {
		fprint(2, RC "usage: mount [-abcn] [-s spec] address mountpoint\n");
		set(FALSE);
		return;
	}
	if (!mount_allowed("mount")) {
		set(FALSE);
		return;
	}
	addr = av[0];
	mountpoint = ns_node(av[1]);

	if (ensuredir(mountpoint, mode | BIND_CREATE) != 0) {
		fprint(2, RC "mount: cannot create %s: %s\n", mountpoint, strerror(errno));
		set(FALSE);
		return;
	}

	/* host:/path -> sshfs */
	if (strchr(addr, ':') != NULL && strchr(addr, '/') != NULL) {
		argc = 0;
		mountcmd[argc++] = "sshfs";
		mountcmd[argc++] = addr;
		mountcmd[argc++] = mountpoint;
		mountcmd[argc++] = "-o";
		mountcmd[argc++] = "reconnect,ServerAliveInterval=15";
		if (spec != NULL) {
			mountcmd[argc++] = "-o";
			mountcmd[argc++] = spec;
		}
		mountcmd[argc] = NULL;

		if (cmd_ok(run_cmd(mountcmd, FALSE))) {
			cto = cleanpath(mountpoint);
			add_bind(addr, cto, mode, BK_FUSE);
			efree(cto);
			set(TRUE);
			return;
		}
		fprint(2, RC "mount: sshfs failed, trying mount(8)\n");
	}

	/* system mount for 9P, NFS or local */
	argc = 0;
	mountcmd[argc++] = "mount";
	if (spec != NULL) {
		mountcmd[argc++] = "-t";
		mountcmd[argc++] = spec;
	}
	mountcmd[argc++] = addr;
	mountcmd[argc++] = mountpoint;
	mountcmd[argc] = NULL;

	if (cmd_ok(run_cmd(mountcmd, FALSE))) {
		cto = cleanpath(mountpoint);
		add_bind(addr, cto, mode, BK_MOUNT);
		efree(cto);
		set(TRUE);
		return;
	}

	fprint(2, RC "mount: failed to mount %s on %s\n", addr, mountpoint);
	set(FALSE);
}

/* ========== unmount [from] mountpoint ========== */

/*
   Remove a namespace binding. If 'from' is specified, only remove
   that specific binding. Otherwise remove all bindings at mountpoint.
   Entries made by mount/import are unmounted from the system too;
   plain binds never touch the kernel. A mount point unknown to the
   bind table is handed to umount(8) / fusermount(1).
*/

extern void b_unmount(char **av) {
	char *from = NULL, *cfrom = NULL, *mp, *cmp;
	int kind = BK_BIND, matched = 0;
	unsigned int h;
	Bind *b;

	av++;
	if (*av == NULL) {
		fprint(2, RC "usage: unmount [from] mountpoint\n");
		set(FALSE);
		return;
	}
	if (av[1] != NULL) {
		from = av[0];
		mp = av[1];
		if (av[2] != NULL) {
			fprint(2, RC "unmount: too many arguments\n");
			set(FALSE);
			return;
		}
	} else {
		mp = av[0];
	}

	cmp = cleanpath(ns_node(mp));
	if (from != NULL)
		cfrom = cleanpath(ns_resolve(from));

	/* what kind of entries are we about to drop? */
	h = pathhash(cmp);
	for (b = bindtab[h]; b != NULL; b = b->n)
		if (bind_matches(b, cmp, from, cfrom)) {
			matched++;
			if (b->kind != BK_BIND)
				kind = b->kind;
			if (from != NULL)
				break;
		}

	if (matched == 0) {
		/* not ours: maybe a mount made outside the shell */
		if (from != NULL || !sysunmount(cmp, BK_BIND, TRUE)) {
			fprint(2, RC "unmount: %s: not mounted\n", mp);
			set(FALSE);
			goto done;
		}
	} else {
		if (kind != BK_BIND && !sysunmount(cmp, kind, FALSE)) {
			fprint(2, RC "unmount: %s: cannot unmount\n", mp);
			set(FALSE);
			goto done;
		}
		remove_bind(cmp, from, cfrom);
		if (kind != BK_BIND) {
			restat(cmp);	/* what is left of the union */
			ns_checkdot();
		}
	}

	if (dashex)
		fprint(2, "unmount %s%s%s\n", from ? from : "", from ? " " : "", cmp);
	set(TRUE);
done:
	efree(cmp);
	efree(cfrom);
}

/* ========== ns [-r] ========== */

/*
   Display the current namespace, grouped by mount point (sorted, so
   a mount point comes before anything bound beneath it) and in union
   order within a group. With -r, output is an rc script that rebuilds
   the same namespace.
*/

typedef struct {
	Bind *b;
	int pos;	/* position in hash chain = union order */
} Nsent;

static int nscmp(const void *a, const void *b) {
	const Nsent *x = a, *y = b;
	int c = strcmp(x->b->to, y->b->to);
	return c != 0 ? c : x->pos - y->pos;
}

static void ns_replay1(Bind *b) {
	fprint(1, "%s %s%S %S\n",
	       b->kind == BK_BIND ? "bind" : "mount",
	       (b->mode & BIND_BEFORE) ? "-b " :
	       (b->mode & BIND_AFTER) ? "-a " : "",
	       b->from, b->to);
}

/*
   Print commands that rebuild one union (v[0..k) in order) with the
   same flags: a union is [-b entries][base][-a entries], so emit the
   base, then the -a entries in order, then the -b entries backwards.
*/
static void ns_replay(Nsent *v, int k) {
	int base, j;

	for (base = 0; base < k - 1 && (v[base].b->mode & BIND_BEFORE); base++)
		;
	ns_replay1(v[base].b);
	for (j = base + 1; j < k; j++)
		ns_replay1(v[j].b);
	for (j = base - 1; j >= 0; j--)
		ns_replay1(v[j].b);
}

extern void b_ns(char **av) {
	int recreate = 0;
	int i, count = 0;
	Bind *b;
	Nsent *v;

	for (++av; *av != NULL && **av == '-'; av++) {
		char *f = *av + 1;
		while (*f) {
			switch (*f++) {
			case 'r': recreate = 1; break;
			default:
				fprint(2, RC "ns: unknown flag -%c\n", f[-1]);
				set(FALSE);
				return;
			}
		}
	}
	if (*av != NULL) {
		fprint(2, RC "usage: ns [-r]\n");
		set(FALSE);
		return;
	}

	for (i = 0; i < BIND_MAX; i++)
		for (b = bindtab[i]; b != NULL; b = b->n)
			count++;

	if (count > 0) {
		int n = 0;
		v = nalloc(count * sizeof *v);
		for (i = 0; i < BIND_MAX; i++)
			for (b = bindtab[i]; b != NULL; b = b->n) {
				v[n].b = b;
				v[n].pos = n;
				n++;
			}
		qsort(v, (size_t) count, sizeof *v, nscmp);

		for (i = 0; i < count; i = n) {
			/* v[i..n) is one mount point's union, in order */
			for (n = i + 1; n < count && streq(v[n].b->to, v[i].b->to); n++)
				;
			if (recreate)
				ns_replay(v + i, n - i);
			else {
				int j;
				for (j = i; j < n; j++) {
					b = v[j].b;
					fprint(1, "%S\t%S\t(%s%s)\n", b->from, b->to,
					       (b->mode & BIND_BEFORE) ? "before" :
					       (b->mode & BIND_AFTER) ? "after" : "replace",
					       b->kind == BK_FUSE ? ", fuse" :
					       b->kind == BK_MOUNT ? ", mount" : "");
				}
			}
		}
	}

	/* also show system mounts if there are no bind entries */
	if (count == 0 && !recreate) {
		int fd = open("/proc/mounts", O_RDONLY);
		if (fd >= 0) {
			char buf[8192];
			int n;
			fprint(1, "# system mounts:\n");
			while ((n = read(fd, buf, sizeof(buf))) > 0)
				writeall(1, buf, n);
			close(fd);
		} else {
			char *mcmd[2];
			mcmd[0] = "mount";
			mcmd[1] = NULL;
			run_cmd(mcmd, FALSE);
		}
	}
	set(TRUE);
}

/* ========== cpu [-h host] [-u user] [-A] cmd [args...] ========== */

/*
   Execute a command on a remote host, in the spirit of Plan 9's
   cpu command. This implementation uses SSH as the transport layer:

   - Puts the local $path ahead of the remote PATH
   - Quotes every argument for the remote shell, so words arrive intact
   - Returns the remote exit status

   -h host   specify remote host (or set $cpu variable)
   -u user   specify remote user
   -A        forward SSH agent
*/

extern void b_cpu(char **av) {
	char *host = NULL, *user = NULL;
	int forward_agent = 0;
	char *sshcmd[16];
	int argc = 0;
	int stat;
	List *s;
	char *remote_cmd, *localpath;
	char **p;

	for (++av; *av != NULL && **av == '-'; av++) {
		char *f = *av + 1;
		switch (*f) {
		case 'h':
			if (f[1] != '\0')
				host = f + 1;
			else if (*++av != NULL)
				host = *av;
			else {
				fprint(2, RC "cpu: -h requires argument\n");
				set(FALSE);
				return;
			}
			break;
		case 'u':
			if (f[1] != '\0')
				user = f + 1;
			else if (*++av != NULL)
				user = *av;
			else {
				fprint(2, RC "cpu: -u requires argument\n");
				set(FALSE);
				return;
			}
			break;
		case 'A':
			forward_agent = 1;
			break;
		default:
			fprint(2, RC "cpu: unknown flag -%c\n", *f);
			set(FALSE);
			return;
		}
	}

	/* host from argument or $cpu variable */
	if (host == NULL) {
		s = varlookup("cpu");
		if (s != NULL)
			host = s->w;
	}
	if (host == NULL) {
		fprint(2, RC "cpu: no host specified (use -h or set $cpu)\n");
		set(FALSE);
		return;
	}

	if (*av == NULL) {
		fprint(2, RC "usage: cpu [-h host] [-u user] [-A] cmd [args...]\n");
		set(FALSE);
		return;
	}

	/* PATH=<local path>:$PATH; cmd args... */
	remote_cmd = "";
	localpath = NULL;
	for (s = varlookup("path"); s != NULL; s = s->n)
		localpath = (localpath == NULL) ? s->w : nprint("%s:%s", localpath, s->w);
	if (localpath != NULL)
		remote_cmd = nprint("PATH=%s:$PATH; ", shquote(localpath));
	for (p = av; *p != NULL; p++)
		remote_cmd = nprint("%s%s%s", remote_cmd, p == av ? "" : " ", shquote(*p));

	argc = 0;
	sshcmd[argc++] = "ssh";
	if (forward_agent)
		sshcmd[argc++] = "-A";
	sshcmd[argc++] = "-o";
	sshcmd[argc++] = "BatchMode=yes";
	if (user != NULL) {
		sshcmd[argc++] = "-l";
		sshcmd[argc++] = user;
	}
	sshcmd[argc++] = "--";
	sshcmd[argc++] = host;
	sshcmd[argc++] = remote_cmd;
	sshcmd[argc] = NULL;

	if (dashex) {
		int i;
		fprint(2, "cpu:");
		for (i = 0; sshcmd[i] != NULL; i++)
			fprint(2, " %s", sshcmd[i]);
		fprint(2, "\n");
	}

	stat = run_cmd(sshcmd, FALSE);
	if (stat == -1)
		set(FALSE);
	else
		setstatus(-1, stat);
	sigchk();
}

/* ========== import [-abc] host path [mountpoint] ========== */

/*
   Import a remote file tree into the local namespace, inspired
   by Plan 9's import command.

   host        ssh host: sshfs host:path mountpoint
   net!host!port  9P dial string: 9pfuse -a path addr mountpoint

   -a  union mount after (fallback)
   -b  union mount before (priority)
   -c  create mount point if needed

   If mountpoint is omitted, uses the same path locally.
*/

extern void b_import(char **av) {
	int mode = BIND_REPLACE;
	char *host, *path, *mp, *addr, *cto;
	char *mountcmd[16];
	int argc;

	for (++av; *av != NULL && **av == '-'; av++) {
		char *f = *av + 1;
		while (*f) {
			switch (*f++) {
			case 'a': mode = (mode & ~BIND_BEFORE) | BIND_AFTER; break;
			case 'b': mode = (mode & ~BIND_AFTER) | BIND_BEFORE; break;
			case 'c': mode |= BIND_CREATE; break;
			default:
				fprint(2, RC "import: unknown flag -%c\n", f[-1]);
				set(FALSE);
				return;
			}
		}
	}

	if (av[0] == NULL || av[1] == NULL || (av[2] != NULL && av[3] != NULL)) {
		fprint(2, RC "usage: import [-abc] host path [mountpoint]\n");
		set(FALSE);
		return;
	}
	if (!mount_allowed("import")) {
		set(FALSE);
		return;
	}
	host = av[0];
	path = av[1];
	mp = ns_node((av[2] != NULL) ? av[2] : path);

	if (ensuredir(mp, mode | BIND_CREATE) != 0) {
		fprint(2, RC "import: cannot create %s: %s\n", mp, strerror(errno));
		set(FALSE);
		return;
	}

	argc = 0;
	if (strchr(host, '!') != NULL) {
		/* 9P server: attach the tree named by path */
		addr = nprint("%s!%s", host, path);
		mountcmd[argc++] = "9pfuse";
		mountcmd[argc++] = "-a";
		mountcmd[argc++] = path;
		mountcmd[argc++] = host;
		mountcmd[argc++] = mp;
	} else {
		addr = nprint("%s:%s", host, path);
		mountcmd[argc++] = "sshfs";
		mountcmd[argc++] = addr;
		mountcmd[argc++] = mp;
		mountcmd[argc++] = "-o";
		mountcmd[argc++] = "reconnect,ServerAliveInterval=15,follow_symlinks";
	}
	mountcmd[argc] = NULL;

	if (dashex)
		fprint(2, "import %s %s -> %s\n", host, path, mp);

	if (cmd_ok(run_cmd(mountcmd, FALSE))) {
		cto = cleanpath(mp);
		add_bind(addr, cto, mode, BK_FUSE);
		efree(cto);
		set(TRUE);
		return;
	}

	fprint(2, RC "import: could not import %s from %s\n", path, host);
	set(FALSE);
}

/* ========== srv [-r] [name [cmd [args...]]] ========== */

/*
   Post or list named services, inspired by Plan 9's /srv.
   A service is a FIFO in the service directory with a detached
   process reading it: whatever is written to the FIFO becomes the
   service's standard input. The service keeps the standard output
   and error srv was given, so redirect them (srv log tee x >/dev/null).

   srv              - list all services
   srv name         - print the service's path, set $srv_name
   srv name cmd ... - start cmd (command or rc function) as service name
   srv -r name      - withdraw the service: it reads end of file, so it
                      can flush and exit (it is terminated after a second)

   A keeper process holds the FIFO open for writing, so the service sees
   one continuous input across many writers; withdrawing the service
   stops the keeper. If the service exits by itself, the keeper removes
   its FIFO, so writers get an error rather than blocking forever.

   The directory is $srvdir, or /tmp/rc-srv.<uid> (private, mode 700).
   State lives on the filesystem, so it survives subshells; the keeper's
   pid, which is also the service's process group, is in .name.pid.
*/

/* the service directory, or NULL (after a message) if unusable */
static char *srvdir(void) {
	static char def[64];
	List *s = varlookup("srvdir");
	struct stat st;

	if (s != NULL && *s->w != '\0') {
		if (!isdir(s->w) && mkdir(s->w, 0700) < 0 && errno != EEXIST) {
			fprint(2, RC "srv: %s: %s\n", s->w, strerror(errno));
			return NULL;
		}
		return s->w;
	}

	snprintf(def, sizeof def, "%s.%ld", SRV_DIR, (long) getuid());
	if (mkdir(def, 0700) < 0 && errno != EEXIST) {
		fprint(2, RC "srv: %s: %s\n", def, strerror(errno));
		return NULL;
	}
	/* a shared /tmp: refuse anything we did not make ourselves */
	if (lstat(def, &st) < 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid()) {
		fprint(2, RC "srv: %s is not a directory owned by you; set $srvdir\n", def);
		return NULL;
	}
	if ((st.st_mode & 077) != 0)
		chmod(def, 0700);
	return def;
}

/* service names are plain file names that do not start with '.' */
static bool srvname_ok(char *name) {
	return *name != '\0' && *name != '.' && strchr(name, '/') == NULL;
}

static pid_t srv_readpid(char *pidpath) {
	char buf[32];
	int fd, n;

	if ((fd = open(pidpath, O_RDONLY)) < 0)
		return 0;
	n = read(fd, buf, sizeof buf - 1);
	close(fd);
	if (n <= 0)
		return 0;
	buf[n] = '\0';
	return (pid_t) atol(buf);
}

/* is anything still reading the FIFO? (zombies do not count) */
static bool srv_hasreader(char *srvpath) {
	int fd = open(srvpath, O_WRONLY | O_NONBLOCK);
	if (fd < 0)
		return FALSE;	/* ENXIO: no reader; ENOENT: no FIFO */
	close(fd);
	return TRUE;
}

/*
   Withdraw a service: stop its keeper so the service reads end of file,
   give it a second to finish, then terminate its process group.
*/
static void srv_stop(char *srvpath, char *pidpath) {
	pid_t pid = srv_readpid(pidpath);
	struct timespec tick;
	int i;

	if (pid > 1 && kill(pid, SIGTERM) == 0) {
		tick.tv_sec = 0;
		tick.tv_nsec = 50 * 1000 * 1000;
		for (i = 0; i < 20 && srv_hasreader(srvpath); i++)
			nanosleep(&tick, NULL);
		if (srv_hasreader(srvpath))
			kill(-pid, SIGTERM);
	}
	unlink(pidpath);
}

/*
   The keeper (runs in its own session, never returns): holds the FIFO
   open for writing, starts the service reading it, writes the pid file
   and reports readiness on syncfd, then waits for the service to end.
*/
static void srv_keeper(char *srvpath, char *pidpath, List *cmd, int syncfd) {
	int rfd, wfd, fd, status;
	pid_t svc;
	struct stat fst, pst;
	char *s;

	setsid();
	signal(SIGTERM, SIG_DFL);	/* srv -r must be able to stop us */
	/* O_NONBLOCK read end first, so neither open waits for the other */
	if ((rfd = open(srvpath, O_RDONLY | O_NONBLOCK)) < 0 ||
	    (wfd = open(srvpath, O_WRONLY)) < 0 || fstat(rfd, &fst) < 0) {
		uerror(srvpath);
		_exit(1);
	}
	if ((fd = open(pidpath, O_WRONLY | O_CREAT | O_TRUNC, 0644)) < 0) {
		uerror(pidpath);
		_exit(1);
	}
	s = nprint("%d\n", (int) getpid());
	writeall(fd, s, strlen(s));
	close(fd);

	if ((svc = fork()) < 0) {
		uerror("fork");
		unlink(pidpath);
		_exit(1);
	}
	if (svc == 0) {
		fcntl(rfd, F_SETFL, fcntl(rfd, F_GETFL) & ~O_NONBLOCK);
		if (rfd != 0) {
			dup2(rfd, 0);
			close(rfd);
		}
		closeallfds(-1, FALSE);	/* includes wfd: only writers keep it open */
		exec(cmd, FALSE);	/* does not return */
		_exit(1);
	}

	/* keep nothing but the write end: not the shell's stdout, not its pipes */
	close(rfd);
	if ((fd = open("/dev/null", O_RDWR)) >= 0) {
		dup2(fd, 0);
		dup2(fd, 1);
		dup2(fd, 2);
	}
	writeall(syncfd, "", 1);
	closeallfds(wfd, FALSE);

	while (waitpid(svc, &status, 0) < 0 && errno == EINTR)
		;
	/* the service ended by itself: withdraw it, unless it was replaced */
	if (stat(srvpath, &pst) == 0 && pst.st_dev == fst.st_dev && pst.st_ino == fst.st_ino)
		unlink(srvpath);
	if (srv_readpid(pidpath) == getpid())
		unlink(pidpath);
	_exit(0);
}

extern void b_srv(char **av) {
	int remove = 0;
	char *dir, *name, *srvpath, *pidpath;
	struct stat st;

	for (++av; *av != NULL && **av == '-'; av++) {
		char *f = *av + 1;
		while (*f) {
			switch (*f++) {
			case 'r': remove = 1; break;
			default:
				fprint(2, RC "srv: unknown flag -%c\n", f[-1]);
				set(FALSE);
				return;
			}
		}
	}

	if ((dir = srvdir()) == NULL) {
		set(FALSE);
		return;
	}

	/* list services by scanning the srv directory */
	if (*av == NULL && !remove) {
		DIR *d;
		struct dirent *ent;
		int found = 0;

		if ((d = opendir(dir)) != NULL) {
			while ((ent = readdir(d)) != NULL) {
				char *type;
				pid_t pid;
				if (ent->d_name[0] == '.')
					continue;
				srvpath = nprint("%s/%s", dir, ent->d_name);
				if (stat(srvpath, &st) != 0)
					continue;
				if (S_ISFIFO(st.st_mode))
					type = "fifo";
				else if (S_ISSOCK(st.st_mode))
					type = "sock";
				else
					type = "file";
				pid = srv_readpid(nprint("%s/.%s.pid", dir, ent->d_name));
				if (pid > 0)
					fprint(1, "%s\t%s\t(%s pid %d%s)\n", ent->d_name,
					       srvpath, type, (int) pid,
					       kill(pid, 0) == 0 || errno == EPERM ? "" : " dead");
				else
					fprint(1, "%s\t%s\t(%s)\n", ent->d_name, srvpath, type);
				found = 1;
			}
			closedir(d);
		}
		if (!found)
			fprint(1, "# no services (srv dir: %s)\n", dir);
		set(TRUE);
		return;
	}

	if (*av == NULL) {
		fprint(2, RC "usage: srv [-r] [name [cmd ...]]\n");
		set(FALSE);
		return;
	}

	name = *av++;
	if (!srvname_ok(name)) {
		fprint(2, RC "srv: bad service name `%s'\n", name);
		set(FALSE);
		return;
	}
	srvpath = nprint("%s/%s", dir, name);
	pidpath = nprint("%s/.%s.pid", dir, name);

	/* stop and remove a service */
	if (remove) {
		bool had_pid = srv_readpid(pidpath) > 0;
		if (lstat(srvpath, &st) != 0 && !had_pid) {
			fprint(2, RC "srv: %s: not found\n", name);
			set(FALSE);
			return;
		}
		srv_stop(srvpath, pidpath);
		unlink(srvpath);
		if (dashex)
			fprint(2, "srv: removed %s\n", name);
		set(TRUE);
		return;
	}

	/* connect to existing service */
	if (*av == NULL) {
		if (stat(srvpath, &st) == 0) {
			varassign(nprint("srv_%s", name), word(srvpath, NULL), FALSE);
			fprint(1, "%s\n", srvpath);
			set(TRUE);
		} else {
			fprint(2, RC "srv: %s: not found\n", name);
			set(FALSE);
		}
		return;
	}

	/* create new service: check the command, make the FIFO, start it */
	if (fnlookup(*av) == NULL && isbuiltin(*av) == NULL && which(*av, TRUE) == NULL) {
		set(FALSE);
		return;
	}

	srv_stop(srvpath, pidpath);	/* replacing a service: stop the old one */
	unlink(srvpath);
	if (mkfifo(srvpath, 0666) < 0) {
		fprint(2, RC "srv: cannot create %s: %s\n", srvpath, strerror(errno));
		set(FALSE);
		return;
	}

	{
		pid_t pid, svc;
		int stat;
		List *cmd = NULL, *tail = NULL, *w;
		char **p;

		for (p = av; *p != NULL; p++) {
			w = word(*p, NULL);
			if (cmd == NULL)
				cmd = w;
			else
				tail->n = w;
			tail = w;
		}

		/* the keeper is not our child, so `wait' does not wait for it */
		pid = rc_fork();
		if (pid == 0) {
			int sync[2];
			char c;
			setsigdefaults(FALSE);
			if (pipe(sync) < 0 || (svc = fork()) < 0) {
				uerror("srv");
				_exit(1);
			}
			if (svc == 0) {
				close(sync[0]);
				srv_keeper(srvpath, pidpath, cmd, sync[1]);
			}
			close(sync[1]);
			_exit(read(sync[0], &c, 1) == 1 ? 0 : 1);
		}
		rc_wait4(pid, &stat, TRUE);
		if (!WIFEXITED(stat) || WEXITSTATUS(stat) != 0) {
			fprint(2, RC "srv: %s: could not start service\n", name);
			unlink(srvpath);
			set(FALSE);
			return;
		}

		/* a service that already finished has no pid left */
		if ((svc = srv_readpid(pidpath)) > 0) {
			varassign("apid", word(nprint("%d", (int) svc), NULL), FALSE);
			if (dashex)
				fprint(2, "srv: %s -> %s (pid %d)\n", name, srvpath, (int) svc);
		}
		set(TRUE);
	}
}

/* ========== rfork [nNeEsfFm] ========== */

/*
   Plan 9's rfork builtin: change the shell's own process attributes
   (see fork(2)). Use @{...} to confine the effect to a subshell.
   Without flags, rfork is rfork ens, as in Plan 9.

     n  private copy of the namespace: on Linux, a new mount namespace
        with private propagation if permitted; the shell's bind table
        is per-process already
     N  clean namespace: as n, and the bind table is emptied
     e  private copy of the environment (already so on Unix)
     E  clean environment: children see no variables or functions until
        they are set again; the shell keeps its own (PATH is kept)
     s  new process (note) group
     f  private copy of the fd table (already so on Unix)
     F  clean fd table: close descriptors above 2 (not rc's input)
     m  no further mounts: mount and import fail
*/

/* best-effort private mount namespace; FALSE (with errno) if unavailable */
static bool private_mounts(void) {
#ifdef __linux__
	if (unshare(CLONE_NEWNS) < 0)
		return FALSE;
	/* without this, mounts propagate back out on shared-root systems */
	if (mount("none", "/", NULL, MS_REC | MS_PRIVATE, NULL) < 0)
		return FALSE;
	return TRUE;
#else
	errno = ENOSYS;
	return FALSE;
#endif
}

extern void b_rfork(char **av) {
	int flags = 0;
	char *f;
	static char *keep[] = { "PATH", NULL };

	if (av[1] == NULL) {
		flags = RFENVG | RFNAMEG | RFNOTEG;
	} else if (av[2] != NULL) {
		fprint(2, RC "usage: rfork [nNeEsfFm]\n");
		set(FALSE);
		return;
	} else {
		for (f = av[1]; *f; f++) {
			switch (*f) {
			case 'n': flags |= RFNAMEG; break;
			case 'N': flags |= RFCNAMEG; break;
			case 'e': flags |= RFENVG; break;
			case 'E': flags |= RFCENVG; break;
			case 's': flags |= RFNOTEG; break;
			case 'f': flags |= RFFDG; break;
			case 'F': flags |= RFCFDG; break;
			case 'm': flags |= RFNOMNT; break;
			default:
				fprint(2, RC "rfork: unknown flag %c\n", *f);
				fprint(2, RC "usage: rfork [nNeEsfFm]\n");
				set(FALSE);
				return;
			}
		}
	}
	if ((flags & RFNAMEG && flags & RFCNAMEG) ||
	    (flags & RFENVG && flags & RFCENVG) ||
	    (flags & RFFDG && flags & RFCFDG)) {
		fprint(2, RC "rfork: copy and clean flags conflict (nN, eE, fF)\n");
		set(FALSE);
		return;
	}

	if (flags & RFNOTEG) {
		/* EPERM: already a session or group leader */
		if (setpgid(0, 0) < 0 && errno != EPERM && dashex)
			fprint(2, "rfork: setpgid: %s\n", strerror(errno));
	}

	if (flags & (RFNAMEG | RFCNAMEG)) {
		if (!private_mounts() && dashex)
			fprint(2, "rfork: kernel mount namespace not private (%s); "
				  "bind table only\n", strerror(errno));
		if (flags & RFCNAMEG)
			dist_cleanup();
	}

	if (flags & RFNOMNT)
		nomnt = TRUE;

	if (flags & RFCENVG)
		env_hide(keep);

	if (flags & RFCFDG)
		closeallfds(-1, TRUE);

	set(TRUE);
}

/* ========== addns from to ========== */

/*
   Convenience command to add a union namespace entry.
   Equivalent to: bind -a from to
   Primarily for use in namespace setup scripts.
*/

extern void b_addns(char **av) {
	char *args[5];
	if (av[1] == NULL || av[2] == NULL || av[3] != NULL) {
		fprint(2, RC "usage: addns from to\n");
		set(FALSE);
		return;
	}
	args[0] = "bind";
	args[1] = "-a";
	args[2] = av[1];
	args[3] = av[2];
	args[4] = NULL;
	b_bind(args);
}

/* ========== Init/Cleanup ========== */

extern void dist_init(void) {
	memzero(bindtab, sizeof(bindtab));
	nbinds = 0;
	nactive = 0;
}

extern void dist_cleanup(void) {
	int i;
	Bind *b, *next;

	for (i = 0; i < BIND_MAX; i++) {
		for (b = bindtab[i]; b != NULL; b = next) {
			next = b->n;
			free_bind(b);
		}
		bindtab[i] = NULL;
	}
	nbinds = 0;
	nactive = 0;
	ns_checkdot();
}

#endif /* RC_DIST */
