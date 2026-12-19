
#define _GNU_SOURCE
#include <stdlib.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/types.h>
#include <pthread.h>
#include <mntent.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <grp.h>
#include <sched.h>
#include <sys/mman.h>
#include <signal.h>
#include <string.h>
#include <errno.h>

static int thread_setresuid(uid_t r, uid_t e, uid_t s)
{
#ifdef SYS_setresuid32
    return syscall(SYS_setresuid32, r, e, s);
#else
    return syscall(SYS_setresuid, r, e, s);
#endif
}

static int thread_setresgid(gid_t r, gid_t e, gid_t s)
{
#ifdef SYS_setresgid32
    return syscall(SYS_setresgid32, r, e, s);
#else
    return syscall(SYS_setresgid, r, e, s);
#endif
}

static int thread_setgroups(size_t n, const gid_t *list)
{
#ifdef SYS_setgroups32
    return syscall(SYS_setgroups32, n, list);
#else
    return syscall(SYS_setgroups, n, list);
#endif
}

#include "runr.h"

#define MAX_MOUNTS 1024
#define MAX_PATH 512

#define errExit(msg)    do { \
                            fprintf(stderr, "error: %s\n", msg); exit(EXIT_FAILURE); \
                        } while (0)

#define BUF_SIZE 1024

char* DEFAULT_SHELL = { "/bin/sh" };

void
copy_file(char* source, char* dest)
{
    int inputFd, outputFd, openFlags;
    mode_t filePerms;
    ssize_t numRead;
    char buf[BUF_SIZE];    

    inputFd = open(source, O_RDONLY);
    if (inputFd == -1)
        errExit("copy_file: opening file");

    openFlags = O_CREAT | O_WRONLY | O_TRUNC;
    filePerms = S_IRUSR | S_IWUSR | S_IXUSR |
	        S_IRGRP | S_IWGRP | S_IXGRP |
                S_IROTH | S_IXOTH;      /* rwxrwxr-x */
    outputFd = open(dest, openFlags, filePerms);
    if (outputFd == -1)
        errExit("copy_file: opening file");

    while ((numRead = read(inputFd, buf, BUF_SIZE)) > 0)
        if (write(outputFd, buf, numRead) != numRead)
            errExit("copy_file: write() returned error or partial write occurred");
    if (numRead == -1)
        errExit("copy_file: read");

    if (close(inputFd) == -1)
        errExit("copy_file: close input");
    if (close(outputFd) == -1)
        errExit("copy_file: close output");
}

void
passwd_add(char* name, int id, int gid, char* home, char* path)
{
    fprintf(stderr, "passwd at %s\n", path);
    FILE* fp = fopen(path, "a");
    if (!fp) {
        errExit("write /etc/passwd");
    }
    fprintf(fp, 
            "%s:x:%d:%d:User:%s:/bin/sh\n",
    		name,
    		id,
    		gid,
    		home);
    fclose(fp);
}

void
group_add2(char* name, int gid, char* path)
{    
    fprintf(stderr, "group at %s\n", path);
    FILE* fp = fopen(path, "a");
    if (!fp) {
        errExit("write /etc/group");
    }
    fprintf(fp, 
            "%s:x:%d:\n",
            name,
            gid); // TODO
    fclose(fp);
}

int
umount_all()
{
    FILE *fp = fopen("/proc/mounts", "r");
    if (!fp) {
        perror("fopen /proc/mounts");
        return 1;
    }

    char mounts[MAX_MOUNTS][MAX_PATH];
    int count = 0;

    char line[1024];
    while (fgets(line, sizeof(line), fp)) {
        char source[MAX_PATH], target[MAX_PATH], fstype[MAX_PATH];
        if (sscanf(line, "%s %s %s", source, target, fstype) == 3) {
            if (count < MAX_MOUNTS) {
                strncpy(mounts[count], target, MAX_PATH);
                count++;
            }
        }
    }
    fclose(fp);

    // Unmount in reverse order
    for (int i = count - 1; i >= 0; i--) {
        if (strcmp(mounts[i], "/") == 0)
            continue;  // never unmount root
        if (strcmp(mounts[i], "/proc") == 0)
            continue;  // never unmount proc
        if (strcmp(mounts[i], "/dev") == 0)
            continue;  

        if (umount2(mounts[i], MNT_DETACH) == -1) {
            fprintf(stderr, "Failed to unmount %s: %s\n",
                    mounts[i], strerror(errno));
        } else {
            //printf("Unmounted %s\n", mounts[i]);
        }
    }

    return 0;
}

static int 
child_func(void *arg)
{
    char *envp[] = {NULL};             // discard env
    struct stat st = {0};
    char old[255] = {};

    t_runr_args *runr_args = (t_runr_args *)arg;
    //system("/bin/sh");

    fprintf(stderr, "alive id=%d gid=%d shell=%s home=%s root=%s\n", 
                        runr_args->id,
		    			runr_args->gid,
					    runr_args->proc, 
					    runr_args->home,
					    runr_args->root);

    fprintf(stderr, "mount-MS_PRIVATE /\n");
    if (mount(NULL, "/", NULL, MS_REC | MS_SLAVE, NULL) == -1)
    {
        errExit("mount-MS_PRIVATE");
    }

    snprintf(old, sizeof(old), "%s/old", runr_args->root); // old directory path
    fprintf(stderr, "old dir '%s'\n", old);
    if (stat(old, &st) == -1)
    {
        if (mkdir(old, S_IRWXU | S_IRWXG | S_IROTH | S_IXOTH) == -1)
        {
            errExit("old dir");
        }
    }
    // ensure that 'new_root' is a mount point
    fprintf(stderr, "mount-MS_BIND %s\n", runr_args->root);
    if (mount(runr_args->root, runr_args->root, NULL, MS_BIND, NULL) == -1)
    {
        errExit("mount-MS_BIND");
    }
    fprintf(stderr, "pivot root to %s\n", runr_args->root);
    if(pivot_root(runr_args->root, old) == -1)
    {
        errExit("pivot root");
    }
    if (chdir("/") == -1) 
    {
        perror("error chdir to new_root");
    }


    /*
    if(umount2(old, MNT_DETACH|MNT_FORCE) == -1) 
    {
        errExit("umount old");
    }
    */
    //umount_all();
    /*
    if(rmdir(old) == -1) 
    {
        /rrExit("rmdir old");
    }
    */
    fprintf(stderr, "mount proc\n");
    if (mkdir("/proc", S_IRWXU | S_IRWXG | S_IROTH | S_IXOTH) == -1) {
        errExit("mkdir /proc");
    }
    if (mount("proc", "/proc", "proc", 0, NULL) == -1)
    {
        errExit("mount /proc");
    }

    // you get a tmpfs
    /*
    if (mount("tmpfs", 
              runr_args->home, 
              "tmpfs",
              0,
              "size=100M,mode=0755"
        ) == -1)
    {
            perror("mount");
            return EXIT_FAILURE;
    }*/    

    // set persmissions and chdir into it
    fprintf(stderr, "chown home\n");
    // TODO create home?
    chown(runr_args->home,  
	  runr_args->id, 
	  runr_args->gid);

    
    fprintf(stderr, "cd '%s' (home)\n", runr_args->home);
    if(chdir(runr_args->home) == -1)
    {
        errExit("cd home");
    }

    // add CAP_NET_RAW and CAP_NET_BIND_SERVICE

    fprintf(stderr, "drop groups\n");
    // remove all groups
    if(setgroups(0, NULL) < 0) {
         errExit("can't remove groups. need sudo."); 
         return -1; 
    }; 
    // change the uid and gid
    if(setresgid(runr_args->gid,
                 runr_args->gid, 
                 runr_args->gid) < 0) { 
         errExit("can't setresgid. need sudo.");
         return -1; 
    }; 
    if(setresuid(runr_args->id, 
                 runr_args->id, 
                 runr_args->id) < 0) {
         errExit("can't setresuid. need sudo."); 
         return -1; 
    };

    //fprintf(stderr, "exec %s\n", runr_args->proc);
    //char* exec_args[] = {runr_args->proc, 0};
    //execve(exec_args[0], exec_args, envp);     // Execute shell
    char* exec_args[] = {"/bin/toybox", "sh", 0};
    fprintf(stderr, "exec %s\n", exec_args[1]);
    execve(exec_args[0], exec_args, envp);     // Execute shell
}

pid_t
runr_start(t_runr_args *arg)
{
    fprintf(stderr, "runr name=%s id=%d gid=%d shell='%s' home='%s'\n", 
                                                     arg->name,
                                                     arg->id,
                                                     arg->gid,
                                                     arg->proc,
                                                     arg->home);
    char template[] = "/tmp/locker.XXXXXX";
    struct stat st = {0};
    char *new_root = mkdtemp(template);
    char path[1024];
    char workdir[1024];

    getcwd(workdir, sizeof(workdir));
    printf("cwd %s\n", workdir);
    printf("mkdtemp at %s\n", new_root);
    if (new_root == NULL)
    {
        errExit("mkdtemp: error: Cannot create tmp directory");   
    }
    if(chmod(new_root, S_IRWXU | S_IRWXG | S_IROTH | S_IXOTH) == -1)
    {
        errExit("chmod tmp");   
    }
    fprintf(stderr, "temp dir %s\n", new_root);
    strncpy(arg->root, new_root, strlen(new_root)+1);

    /*
    if(chdir(new_root) == -1)
    {
        errExit("chdir new_root");	 
    }*/

    snprintf(path, sizeof(path), "%s/etc", new_root);
    fprintf(stderr, "etc (%s)\n", path);
    if (mkdir(path, S_IRWXU | S_IRWXG | S_IROTH | S_IXOTH) == -1)
    {
        errExit("etc dir");
    }

    fprintf(stderr, "group %s\n", arg->name);
    snprintf(path, sizeof(path), "%s/etc/group", new_root);
    group_add2(arg->name, arg->gid, path);

    fprintf(stderr, "passwd\n");
    snprintf(path, sizeof(path), "%s/etc/passwd", new_root);
    passwd_add("root", 0, 0, "/root", path);
    passwd_add(arg->name, arg->id, arg->gid, arg->home, path);


    // home dir
    fprintf(stderr, "home\n");
    snprintf(path, sizeof(path), "%s/home", new_root);
    if (stat(path, &st) == -1) // home must exist
    {
         if(mkdir(path, S_IRWXU | S_IRWXG | S_IROTH | S_IXOTH) == -1)
         {
             errExit("mkdir home");
         }
    }
    snprintf(path, sizeof(path), "%s/home/%s", new_root, arg->name);
    fprintf(stderr, "userhome=%s\n", path);
    if(mkdir(path, S_IRWXU | S_IRWXG | S_IROTH | S_IXOTH) == -1)
    {
        errExit("mkdir userhome");
    }

    fprintf(stderr, "bin\n");
    snprintf(path, sizeof(path), "%s/bin", new_root);
    if (stat(path, &st) == -1) // home must exist
    {
         if(mkdir(path, S_IRWXU | S_IRWXG | S_IROTH | S_IXOTH) == -1)
         {
             errExit("mkdir bin");
         }
    }
    
    char* shell_prog = "busybox";
    snprintf(path, sizeof(path), "%s/bin/busybox", new_root);
    printf("copy busybox from %s to %s\n", shell_prog, path);
    copy_file(shell_prog, path);
    /*
    if(link(shell_prog, path) != 0); // TODO security
    {
        errExit("link shell_prog");
    }*/

    pid_t pid = -1;
    char *stack = mmap(NULL,
                       STACK_SIZE,
                       PROT_READ | PROT_WRITE,  // rw-
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, // private stack, not shared
                       -1,
                       0);
    if (stack == MAP_FAILED)
    {
        errExit("mmap");
        exit(1);
    }
    // need to fork for unshare
    // https://lwn.net/Articles/531419/
    if ((pid = clone(child_func,         // called routine
        	     stack + STACK_SIZE,      // stack top
        	     CLONE_NEWNS | CLONE_NEWPID | SIGCHLD,  //
        	     arg)) == -1)            // function argument
    {
        errExit("clone failed.");
        exit(1);
    }

    return pid; // TODO return rc
}

int 
runr_container(t_runr_args *runr_args)
{
    char template[] = "/tmp/locker.XXXXXX";
    struct stat st = {0};
    char *new_root;
    char path [1024] = {0};
    char old [1024] = {0};

    pid_t tid = gettid();

    fprintf(stderr, "thread id %d\n", tid);

    FILE *fp = fopen("/proc/mounts", "r");
    if (!fp) {
        perror("fopen /proc/mounts");
        return 1;
    }

    char mounts[MAX_MOUNTS][MAX_PATH];
    int count = 0;

    char line[1024];
    while (fgets(line, sizeof(line), fp)) {
        char source[MAX_PATH], target[MAX_PATH], fstype[MAX_PATH];
        if (sscanf(line, "%s %s %s", source, target, fstype) == 3) {
            if (count < MAX_MOUNTS) {
                strncpy(mounts[count], target, MAX_PATH);
                count++;
            }
        }
    }
    fclose(fp);

    // root directory
    new_root = mkdtemp(template);
    if (chmod(new_root, 0755) != 0) {   /* rwxr-xr-x */
        errExit("chmod new_root");
    }

    //chown(new_root, runr_args->id, runr_args->gid);

    snprintf(path, sizeof(path), "%s/etc", new_root);
    fprintf(stderr, "etc (%s)\n", path);
    if (mkdir(path, S_IRWXU | S_IRWXG | S_IROTH | S_IXOTH) == -1)
    {
        errExit("etc dir");
    }

    fprintf(stderr, "group %s\n", runr_args->name);
    snprintf(path, sizeof(path), "%s/etc/group", new_root);
    group_add2("root", 0, path);
    group_add2(runr_args->name, runr_args->gid, path);

    fprintf(stderr, "passwd\n");
    snprintf(path, sizeof(path), "%s/etc/passwd", new_root);
    passwd_add("root", 0, 0, "/root", path);
    passwd_add(runr_args->name, runr_args->id, runr_args->gid, 
        runr_args->home, path);


    // home dir TODO user home
    fprintf(stderr, "home\n");
    snprintf(path, sizeof(path), "%s/home", new_root);
    if (stat(path, &st) == -1) // home must exist
    {
         if(mkdir(path, S_IRWXU | S_IRWXG | S_IROTH | S_IXOTH) == -1)
         {
             errExit("mkdir home");
         }
    }
    snprintf(path, sizeof(path), "%s/home/%s", new_root, runr_args->name);
    fprintf(stderr, "userhome=%s\n", path);
    if(mkdir(path, S_IRWXU | S_IRWXG | S_IROTH | S_IXOTH) == -1)
    {
        errExit("mkdir userhome");
    }

    fprintf(stderr, "bin\n");
    snprintf(path, sizeof(path), "%s/bin", new_root);
    if (stat(path, &st) == -1) // home must exist
    {
         if(mkdir(path, S_IRWXU | S_IRWXG | S_IROTH | S_IXOTH) == -1)
         {
             errExit("mkdir bin");
         }
    }

    char* shell_prog = "busybox";
    snprintf(path, sizeof(path), "%s/bin/busybox", new_root);
    printf("copy shell_prog from %s to %s\n", shell_prog, path);
    copy_file(shell_prog, path);

    if (unshare(CLONE_NEWNS) == -1) 
    {
        perror("unshare");
        exit(1);
    }
    snprintf(path, sizeof(path), "%s/bin/sh", new_root);
    symlink("/bin/busybox", path);
    symlink("/bin/busybox", "/bin/id");

    // stop umount propagation
    fprintf(stderr, "mount-MS_PRIVATE /\n");
    if (mount(NULL, "/", NULL, MS_REC | MS_SLAVE, NULL) == -1)
    {
        errExit("mount-MS_PRIVATE");
    }
    
    snprintf(path, sizeof(path), "%s/dev", new_root);
    if (mkdir(path, S_IRWXU | S_IRWXG | S_IROTH | S_IXOTH) == -1)
    {
        errExit("mkdir dev dir");
    }
    // bind mount /dev
    if (mount("/dev", path, NULL, MS_BIND | MS_REC, NULL) != 0) 
    {
        errExit("mount bind dev");
    }

    // devpts
    /*
    snprintf(path, sizeof(path), "%s/dev/pts", new_root);
    if (mkdir(path, S_IRWXU | S_IRWXG | S_IROTH | S_IXOTH) == -1)
    {
        errExit("mkdir devpts dir");
    }
    if (mount("/dev", path, NULL, MS_BIND | MS_REC, NULL) != 0) {
        errExit("mount bind devpts");
    }
    */

    for (int i = count - 1; i >= 0; i--) {
        fprintf(stdout, "? %s\n", mounts[i]);
        if (strcmp(mounts[i], "/") == 0) continue; 
        //if (strcmp(mounts[i], "/proc") == 0) continue; 
        if (strncmp(mounts[i], "/dev", 4) == 0) continue; 
        if (strncmp(mounts[i], "/dev/pts", 8) == 0) continue; 
        if (strncmp(mounts[i], "/tmp", 4) == 0) continue; 
        if (strncmp(mounts[i], "/sys", 4) == 0) continue;
        //if (strcmp(mounts[i], "/run") == 0) continue;  

        if (umount2(mounts[i], MNT_DETACH) == -1) {
            fprintf(stderr, "Failed to unmount %s: %s\n",
                    mounts[i], strerror(errno));
        } else {
            fprintf(stdout, "Unmounted %s\n", mounts[i]);
        }
    }

    // create a old dir pivot point
    snprintf(old, sizeof(old), "%s/old", new_root); // old directory path
    fprintf(stderr, "old dir '%s'\n", old);
    if (mkdir(old, S_IRWXU | S_IRWXG | S_IROTH | S_IXOTH) == -1)
    {
        errExit("mkdir old dir");
    }
    
    // ensure that 'new_root' is a mount point
    fprintf(stderr, "mount-MS_BIND %s\n", new_root);
    if (mount(new_root, new_root, NULL, MS_BIND | MS_REC, NULL) == -1)
    {
        errExit("mount-MS_BIND");
    }
    
    fprintf(stderr, "pivot root to %s\n", new_root);
    if(pivot_root(new_root, old) == -1)
    {
        errExit("pivot root");
    }
    if (umount2("/old", MNT_DETACH) == -1) 
    {
        fprintf(stderr, "Failed to unmount old");
    } 

    if (chdir("/") == -1) 
    {
        perror("error chdir to new_root");
    }

    fprintf(stderr, "mount proc\n");
    if (mkdir("/proc", S_IRWXU | S_IRWXG | S_IROTH | S_IXOTH) == -1) {
        errExit("mkdir /proc");
    }
    if (mount("proc", "/proc", "proc", 0, NULL) == -1)
    {
        errExit("mount /proc");
    }

    /*
    if(setgroups(0, NULL) < 0) {
         errExit("can't remove groups. need sudo."); 
         return -1; 
    }
    // change the uid and gid
    if(setresgid(runr_args->gid,
                 runr_args->gid, 
                 runr_args->gid) < 0) { 
         errExit("can't setresgid. need sudo.");
         return -1; 
    } 
    if(setresuid(runr_args->id, 
                 runr_args->id, 
                 runr_args->id) < 0) {
         errExit("can't setresuid. need sudo."); 
         return -1; 
    }
    */

    system("/bin/busybox --install /bin");

    if(thread_setgroups(0, NULL) < 0) {
         errExit("can't remove groups. need sudo."); 
         return -1; 
    }
    // change the uid and gid
    if(thread_setresgid(runr_args->gid,
                 runr_args->gid, 
                 runr_args->gid) < 0) { 
         errExit("can't setresgid. need sudo.");
         return -1; 
    } 
    if(thread_setresuid(runr_args->id, 
                 runr_args->id, 
                 runr_args->id) < 0) {
         errExit("can't setresuid. need sudo."); 
         return -1; 
    }

    if (setenv("SHELL", "/bin/sh", 1) != 0) perror("setenv");
    if (setenv("PATH", "/bin", 1) != 0) perror("setenv");
        
    snprintf(path, sizeof(path), "/home/%s", runr_args->name);
    chdir(path);
}

int 
runr_droppriv_lite(t_runr_args *runr_args)
{
    fprintf(stderr, "runr_droppriv_lite\n");
    char template[] = "/tmp/locker.XXXXXX";

    // to use chdir in a thread
    if (unshare(CLONE_NEWNS) == -1) 
    {
        perror("unshare");
        exit(1);
    }

    // first change the user and then create temp (t sticky bit)
    if(thread_setgroups(0, NULL) < 0) {
         errExit("can't remove groups. need sudo."); 
         return -1; 
    }
    // change the uid and gid
    if(thread_setresgid(runr_args->gid,
                 runr_args->gid, 
                 runr_args->gid) < 0) { 
         errExit("can't setresgid. need sudo.");
         return -1; 
    } 
    if(thread_setresuid(runr_args->id, 
                 runr_args->id, 
                 runr_args->id) < 0) {
         errExit("can't setresuid. need sudo."); 
         return -1; 
    }

    char *workdir = mkdtemp(template);
    fprintf(stderr, "workdir %s\n", workdir);
    if (workdir == NULL)
    {
        errExit("mkdtemp: error: Cannot create tmp directory");   
    }
    /*if(chmod(workdir, 
             S_IRWXU | S_IRWXG | S_IROTH | S_IXOTH) == -1)
    {
        errExit("chmod tmp");   
    }
    if(chown(workdir,  runr_args->id, runr_args->gid) == -1)
    {
        errExit("chown tmp"); 
    }*/
    chdir(workdir);
    strcpy(runr_args->home, workdir);
    //fprintf(stderr, "workdir dir %s\n", runr_args->home);
}