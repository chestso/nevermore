/* test_temp_file.c - the shared temp file (src/temp_file.c).
 *
 * Pure C against the real filesystem: the temp root is pinned to a
 * scratch subdir so the created name, the 0600 mode, the bytes and
 * the removal are observable, never left in the machine's temp dir.
 */

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static void unpin_tmpdir(void);
#define TEST_AFTER_EACH() \
    do {                  \
        unpin_tmpdir();   \
    } while (0)

#include "temp_file.h"
#include "test_helpers.h"
#include "test_net_helpers.h"

#define TM_DIR_MAX (TEST_SCRATCH_DIR_MAX + 32)

/* MinGW has no setenv (POSIX); the tests only ever set/replace. */
static void set_env(const char *name, const char *value)
{
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

static void unset_env(const char *name)
{
#ifdef _WIN32
    _putenv_s(name, "");
#else
    unsetenv(name);
#endif
}

typedef struct
{
    const char *name;
    char saved[512];
    int had;
} SavedEnv;

static SavedEnv g_saved[3];
static int g_saved_n;

static void pin_one(const char *name, const char *value)
{
    const char *old = getenv(name);
    SavedEnv *s = &g_saved[g_saved_n++];
    s->name = name;
    s->had = old != NULL && strlen(old) < sizeof(s->saved);
    if (s->had)
        snprintf(s->saved, sizeof(s->saved), "%s", old);
    set_env(name, value);
}

static void unpin_tmpdir(void)
{
    while (g_saved_n > 0) {
        SavedEnv *s = &g_saved[--g_saved_n];
        if (s->had)
            set_env(s->name, s->saved);
        else
            unset_env(s->name);
    }
}

/* A fresh scratch subdir pinned as the temp root: TMPDIR on POSIX;
 * Windows' GetTempPathW reads TMP/TEMP, so those are pinned too. */
static const char *tmpdir_begin(void)
{
    static char d[TM_DIR_MAX];
    snprintf(d, sizeof(d), "%s/cliptemp", test_scratch_dir());
    if (!test_wipe_tree(d)) {
        fprintf(stderr, "  setup: cannot wipe %s\n", d);
        exit(1);
    }
    if (mkdir(d, 0755) != 0) {
        fprintf(stderr, "  setup: cannot create %s\n", d);
        exit(1);
    }
#ifdef _WIN32
    pin_one("TMP", d);
    pin_one("TEMP", d);
#else
    pin_one("TMPDIR", d);
#endif
    return d;
}

static int tmp_files(const char *dir)
{
    DIR *dp = opendir(dir);
    if (!dp)
        return -1;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(dp)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        n++;
    }
    closedir(dp);
    return n;
}

static const char *base_name(const char *path)
{
    const char *base = path;
    for (const char *p = path; *p; p++)
        if (*p == '/' || *p == '\\')
            base = p + 1;
    return base;
}

static int file_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

static void test_create_empty_and_mode(void)
{
    const char *dir = tmpdir_begin();
    char path[700];
    ASSERT_EQ(nm_temp_file_create(path, sizeof(path)), 0);
    ASSERT_TRUE(strncmp(base_name(path), "nevermore-tmp-", 14) == 0);
    struct stat st;
    ASSERT_EQ(stat(path, &st), 0);
    ASSERT_EQ(st.st_size, 0);
#ifndef _WIN32
    ASSERT_EQ(st.st_mode & 0777, 0600);
#endif
    ASSERT_EQ(tmp_files(dir), 1);
    nm_temp_file_remove(path);
    ASSERT_FALSE(file_exists(path));
    ASSERT_EQ(tmp_files(dir), 0);
}

static void test_write_reads_back(void)
{
    const char *dir = tmpdir_begin();
    char path[700];
    static const char bytes[] = { 'a', '\0', 'b' };
    ASSERT_EQ(nm_temp_file_write(bytes, sizeof(bytes), path, sizeof(path)),
              0);
    FILE *f = fopen(path, "rb");
    ASSERT_NOT_NULL(f);
    char got[8];
    size_t n = fread(got, 1, sizeof(got), f);
    int eof = feof(f) || fgetc(f) == EOF;
    fclose(f);
    ASSERT_EQ(n, sizeof(bytes));
    ASSERT_EQ(memcmp(got, bytes, sizeof(bytes)), 0);
    ASSERT_TRUE(eof);
    ASSERT_EQ(tmp_files(dir), 1);
    nm_temp_file_remove(path);
    ASSERT_EQ(tmp_files(dir), 0);
}

static void test_two_creates_are_distinct(void)
{
    const char *dir = tmpdir_begin();
    char a[700], b[700];
    ASSERT_EQ(nm_temp_file_create(a, sizeof(a)), 0);
    ASSERT_EQ(nm_temp_file_create(b, sizeof(b)), 0);
    ASSERT_TRUE(strcmp(a, b) != 0);
    ASSERT_TRUE(file_exists(a));
    ASSERT_TRUE(file_exists(b));
    ASSERT_EQ(tmp_files(dir), 2);
    nm_temp_file_remove(a);
    nm_temp_file_remove(b);
    ASSERT_EQ(tmp_files(dir), 0);
}

static void test_remove(void)
{
    tmpdir_begin();
    nm_temp_file_remove(NULL);
    nm_temp_file_remove("");
    char path[700];
    ASSERT_EQ(nm_temp_file_create(path, sizeof(path)), 0);
    ASSERT_TRUE(file_exists(path));
    nm_temp_file_remove(path);
    ASSERT_FALSE(file_exists(path));
}

static void test_small_cap_leaves_nothing(void)
{
    const char *dir = tmpdir_begin();
    char path[4];
    ASSERT_EQ(nm_temp_file_create(path, sizeof(path)), -1);
    ASSERT_EQ(tmp_files(dir), 0);
    ASSERT_EQ(nm_temp_file_create(path, 0), -1);
    ASSERT_EQ(nm_temp_file_write("abc", 3, path, sizeof(path)), -1);
    ASSERT_EQ(tmp_files(dir), 0);
}

int main(void)
{
    if (test_chdir_to_scratch() != 0) {
        fprintf(stderr, "cannot enter a scratch directory\n");
        return 1;
    }
    printf("test_temp_file:\n");
    RUN_TEST(test_create_empty_and_mode);
    RUN_TEST(test_write_reads_back);
    RUN_TEST(test_two_creates_are_distinct);
    RUN_TEST(test_remove);
    RUN_TEST(test_small_cap_leaves_nothing);
    TEST_SUMMARY();
}
