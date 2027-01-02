#define _GNU_SOURCE
#include <sched.h>
#include <unistd.h>
#include <stdlib.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <seccomp.h>

#define STACK_SIZE (1024 * 1024 * 4)
#define CGROUP_PATH "/sys/fs/cgroup/mycontainer"

int sync_pipe[2];

static int pivot_root(const char *new_root, const char *put_old) {
    return syscall(SYS_pivot_root, new_root, put_old);
}

static int apply_seccomp_filter(void) {
    scmp_filter_ctx ctx = seccomp_init(SCMP_ACT_ALLOW);
    if (!ctx) {
        fprintf(stderr, "seccomp_init failed\n");
        return -1;
    }

    seccomp_rule_add(ctx, SCMP_ACT_KILL, SCMP_SYS(mount), 0);
    seccomp_rule_add(ctx, SCMP_ACT_KILL, SCMP_SYS(umount2), 0);
    seccomp_rule_add(ctx, SCMP_ACT_KILL, SCMP_SYS(reboot), 0);
    seccomp_rule_add(ctx, SCMP_ACT_KILL, SCMP_SYS(ptrace), 0);
    seccomp_rule_add(ctx, SCMP_ACT_KILL, SCMP_SYS(pivot_root), 0);

    if (seccomp_load(ctx) != 0) {
        fprintf(stderr, "seccomp_load failed\n");
        seccomp_release(ctx);
        return -1;
    }

    seccomp_release(ctx);
    return 0;
}

static int write_file(const char *path, const char *value) {
    FILE *f = fopen(path, "w");
    if (!f) {
        perror(path);
        return -1;
    }
    fprintf(f, "%s", value);
    fclose(f);
    return 0;
}

static int setup_cgroup(pid_t pid) {
    char path[512];
    char pidbuf[32];

    mkdir(CGROUP_PATH, 0755);

    snprintf(path, sizeof(path), "%s/memory.max", CGROUP_PATH);
    write_file(path, "100M");

    snprintf(path, sizeof(path), "%s/pids.max", CGROUP_PATH);
    write_file(path, "20");

    snprintf(path, sizeof(path), "%s/cgroup.procs", CGROUP_PATH);
    snprintf(pidbuf, sizeof(pidbuf), "%d", pid);
    return write_file(path, pidbuf);
}

static void run_cmd(const char *cmd) {
    printf("[parent] $ %s\n", cmd);
    system(cmd);
}

static void setup_network_host_side(pid_t pid) {
    char cmd[256];

    run_cmd("ip link add veth-host type veth peer name veth-child");

    snprintf(cmd, sizeof(cmd), "ip link set veth-child netns %d", pid);
    run_cmd(cmd);

    run_cmd("ip addr add 172.17.0.1/16 dev veth-host");
    run_cmd("ip link set veth-host up");
}

static void setup_network_child_side(void) {
    run_cmd("ip link set lo up");
    run_cmd("ip link set veth-child name eth0");
    run_cmd("ip addr add 172.17.0.2/16 dev eth0");
    run_cmd("ip link set eth0 up");
}

static int do_pivot_root(const char *new_root) {
    char put_old_path[512];
    const char *put_old = "old_root";

    if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) == -1) {
        perror("mount MS_PRIVATE");
        return -1;
    }
    if (mount(new_root, new_root, NULL, MS_BIND | MS_REC, NULL) == -1) {
        perror("mount MS_BIND");
        return -1;
    }

    snprintf(put_old_path, sizeof(put_old_path), "%s/%s", new_root, put_old);
    mkdir(put_old_path, 0777);

    if (chdir(new_root) == -1) {
        perror("chdir new_root");
        return -1;
    }
    if (pivot_root(".", put_old) == -1) {
        perror("pivot_root");
        return -1;
    }
    if (chdir("/") == -1) {
        perror("chdir /");
        return -1;
    }
    if (umount2(put_old, MNT_DETACH) == -1) {
        perror("umount2 old_root");
        return -1;
    }
    rmdir(put_old);

    if (mount("proc", "/proc", "proc", 0, NULL) == -1) {
        perror("mount /proc");
        return -1;
    }

    return 0;
}

static int child_func(void *arg) {
    char *new_root = (char *)arg;
    char buf;

    close(sync_pipe[1]);

    printf("[child] PID inside new namespace: %d\n", getpid());
    printf("[child] waiting for parent to finish networking/cgroup setup...\n");
    read(sync_pipe[0], &buf, 1);
    close(sync_pipe[0]);

    printf("[child] configuring network interface...\n");
    setup_network_child_side();

    printf("[child] pivoting root to %s...\n", new_root);
    if (do_pivot_root(new_root) != 0) {
        fprintf(stderr, "[child] pivot_root setup failed\n");
        return EXIT_FAILURE;
    }

    printf("[child] applying seccomp filter...\n");
    if (apply_seccomp_filter() != 0) {
        fprintf(stderr, "[child] seccomp setup failed\n");
        return EXIT_FAILURE;
    }

    printf("[child] handing off to /bin/sh\n");
    char *child_args[] = {"/bin/sh", NULL};
    execv(child_args[0], child_args);

    perror("execv");
    return EXIT_FAILURE;
}

int main(int argc, char *argv[]) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <path_to_new_root>\n", argv[0]);
        return EXIT_FAILURE;
    }

    if (pipe(sync_pipe) == -1) {
        perror("pipe");
        return EXIT_FAILURE;
    }

    void *stack = malloc(STACK_SIZE);
    if (!stack) {
        perror("malloc");
        return EXIT_FAILURE;
    }
    void *stack_top = stack + STACK_SIZE;

    pid_t cpid = clone(child_func, stack_top,
                        CLONE_NEWPID | CLONE_NEWNS | CLONE_NEWNET | SIGCHLD,
                        argv[1]);

    if (cpid == -1) {
        perror("clone");
        free(stack);
        return EXIT_FAILURE;
    }

    close(sync_pipe[0]);

    printf("[parent] child PID on host: %d\n", cpid);

    printf("[parent] setting up networking...\n");
    setup_network_host_side(cpid);

    printf("[parent] setting up cgroup...\n");
    setup_cgroup(cpid);

    printf("[parent] releasing child to continue\n");
    write(sync_pipe[1], "x", 1);
    close(sync_pipe[1]);

    int status;
    waitpid(cpid, &status, 0);
    printf("[parent] child exited, status: %d\n", status);

    free(stack);
    return EXIT_SUCCESS;
}
