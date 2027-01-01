/* processors.c -- check Linux cgroup CPU limits
 * Copyright (C) 2026 pingz contributors
 * For conditions of distribution and use, see copyright notice in LICENSE.md
 */

#include "pz_port.h"

static int write_quota(const char *path, const char *quota) {
    FILE *file = fopen(path, "w");
    if (file == NULL)
        return 0;
    int written = fputs(quota, file);
    return fclose(file) == 0 && written >= 0;
}

static int check(char *group, char *mountinfo, int32_t count, int32_t expected) {
    FILE *groups = fmemopen(group, strlen(group), "r");
    FILE *mounts = fmemopen(mountinfo, strlen(mountinfo), "r");
    int32_t result = -1;
    if (groups != NULL && mounts != NULL)
        result = pz_cgroup_cpu_limit(groups, mounts, count);
    if (mounts != NULL)
        fclose(mounts);
    if (groups != NULL)
        fclose(groups);
    if (result != expected)
        fprintf(stderr, "%s cgroup limit: got %d, expected %d\n", group, result, expected);
    return result == expected;
}

int main(void) {
    char directory[] = "/tmp/pingz-processors-XXXXXX";
    if (mkdtemp(directory) == NULL) {
        perror("mkdtemp");
        return 1;
    }
    if (chdir(directory) != 0) {
        perror("chdir");
        rmdir(directory);
        return 1;
    }

    char mountinfo[256], namespace_mount[256];
    snprintf(mountinfo, sizeof(mountinfo),
        "11 1 0:2 /job\\040root %s/cpu\\040view rw shared:2 - cgroup2 cgroup rw\n", directory);
    snprintf(namespace_mount, sizeof(namespace_mount),
        "12 1 0:2 / %s/cpu\\040view rw - cgroup2 cgroup rw\n", directory);
    int ok = mkdir("cpu view", 0700) == 0 && mkdir("cpu view/team", 0700) == 0 &&
        mkdir("cpu view/team/worker", 0700) == 0 &&
        write_quota("cpu view/cpu.max", "550000 100000\n") &&
        write_quota("cpu view/team/cpu.max", "210000 100000\n") &&
        write_quota("cpu view/team/worker/cpu.max", "max 100000\n");
    if (!ok) {
        perror("creating cgroup fixture");
    } else {
        ok &= check("9:cpu:/old\n0::/job root/team/worker\n", mountinfo, 16, 3);
        ok &= check("0::/job root/team/worker\n", mountinfo, 2, 2);
        ok &= check("0::/job root-other/team/worker\n", mountinfo, 16, 16);
        ok &= check("0::/job root\n", mountinfo, 16, 6);
        ok &= check("0::/\n", namespace_mount, 16, 6);
        ok &= write_quota("cpu view/team/worker/cpu.max", "50000 100000\n") &&
            check("0::/job root/team/worker\n", mountinfo, 16, 1);
    }

    unlink("cpu view/team/worker/cpu.max");
    unlink("cpu view/team/cpu.max");
    unlink("cpu view/cpu.max");
    rmdir("cpu view/team/worker");
    rmdir("cpu view/team");
    rmdir("cpu view");
    rmdir(directory);
    return !ok;
}
