/* dist.h: Plan 9-style distributed OS commands for Unix rc */

#ifndef DIST_H
#define DIST_H

/*
   Plan 9 namespace binding modes:
   BIND_BEFORE  - new directory appears before old (union mount, priority)
   BIND_AFTER   - new directory appears after old (union mount, fallback)
   BIND_REPLACE - new directory replaces old (default)
   BIND_CREATE  - create the mount point if it does not exist
*/
enum {
	BIND_REPLACE = 0,
	BIND_BEFORE  = 1,
	BIND_AFTER   = 2,
	BIND_CREATE  = 4
};

/*
   What backs a namespace entry; decides how unmount tears it down.
   BK_BIND  - shell bind table only, nothing to undo in the kernel
   BK_FUSE  - FUSE mount (sshfs, 9pfuse): fusermount -u / umount
   BK_MOUNT - kernel mount via mount(8): umount
*/
enum {
	BK_BIND  = 0,
	BK_FUSE  = 1,
	BK_MOUNT = 2
};

/*
   Plan 9 rfork flags, as letters for rc's rfork builtin (see fork(2)).
   Lower case gives a private copy, upper case a clean slate:
   n RFNAMEG   private copy of the namespace
   N RFCNAMEG  clean namespace
   e RFENVG    private copy of the environment
   E RFCENVG   clean environment
   s RFNOTEG   new note (process) group
   f RFFDG     private copy of the fd table
   F RFCFDG    clean fd table
   m RFNOMNT   no further mounts
*/
enum {
	RFNAMEG  = (1 << 0),
	RFCNAMEG = (1 << 1),
	RFENVG   = (1 << 2),
	RFCENVG  = (1 << 3),
	RFNOTEG  = (1 << 4),
	RFFDG    = (1 << 5),
	RFCFDG   = (1 << 6),
	RFNOMNT  = (1 << 7)
};

/* bind table hash buckets */
#define BIND_MAX 256

/*
   Default service directory prefix; the uid is appended
   (/tmp/rc-srv.1000) so users cannot interfere with each other.
   Set $srvdir to use another directory.
*/
#define SRV_DIR "/tmp/rc-srv"

/* Namespace bind table entry */
typedef struct Bind Bind;
struct Bind {
	char *from;		/* source path */
	char *to;		/* mount point */
	int mode;		/* BIND_BEFORE, BIND_AFTER, BIND_REPLACE */
	int kind;		/* BK_BIND, BK_FUSE, BK_MOUNT */
	dev_t dev;		/* identity of the mount point directory, */
	ino_t ino;		/* matched while walking a path */
	Bind *n;		/* next entry in hash chain */
};

/* dist.c prototypes */
extern void dist_init(void);
extern void dist_cleanup(void);

/* builtin implementations */
extern void b_bind(char **);
extern void b_mount(char **);
extern void b_unmount(char **);
extern void b_ns(char **);
extern void b_cpu(char **);
extern void b_import(char **);
extern void b_srv(char **);
extern void b_rfork(char **);
extern void b_addns(char **);

/*
   Path resolution through the bind table, used by cd and by command
   lookup (which). Both are the identity when there are no binds.
*/
extern char *ns_resolve(char *path);	/* the file a path names */
extern int ns_chdir(char *path);	/* chdir(2) through the namespace */

#endif /* DIST_H */
