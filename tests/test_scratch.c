/* The scratch dir's contract (test_net_helpers.h): what
 * test_wipe_tree() removes, what it must never walk, and the
 * once-per-process prepare that keeps a run handed an earlier run's
 * PID from inheriting that run's files. Pure harness: no src/ source,
 * no nacre, no socket.
 *
 * main() deliberately does NOT prepare. The first test plants the tree
 * an earlier run would have left behind and lets the process's ONE
 * prepare prove it is gone, so it has to run before anything else. */

#include "test_helpers.h"
#include "test_net_helpers.h"

/* "<scratch>/<name>" into a caller's buffer. */
static void under(char *out, size_t cap, const char *name)
{
    snprintf(out, cap, "%s/%s", test_scratch_dir(), name);
}

static int put_file(const char *path, const char *body)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        return -1;
    int ok = fputs(body, f) >= 0;
    return fclose(f) == 0 && ok ? 0 : -1;
}

/* Is `path` itself gone? Never stat(): a dangling link would read as
 * gone, and a link this helper removed must really be gone. */
static int gone(const char *path)
{
#ifdef _WIN32
    struct _finddata_t e;
    intptr_t h = _findfirst(path, &e);
    if (h == -1)
        return 1;
    _findclose(h);
    return 0;
#else
    struct stat st;
    return lstat(path, &st) != 0 && errno == ENOENT;
#endif
}

static int is_dir(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

/* A link to `target` at `link`: a POSIX symlink, a Windows junction
 * (which needs no privilege). 1 when the link is there, 0 when this
 * box will not make one — then the link cases are not its business. */
static int make_link(const char *link, const char *target)
{
#ifdef _WIN32
    char l[700], t[700], cmd[1600];
    snprintf(l, sizeof(l), "%s", link);
    snprintf(t, sizeof(t), "%s", target);
    for (char *p = l; *p; p++)
        if (*p == '/')
            *p = '\\';
    for (char *p = t; *p; p++)
        if (*p == '/')
            *p = '\\';
    snprintf(cmd, sizeof(cmd), "cmd /c mklink /J \"%s\" \"%s\" >NUL 2>&1",
             l, t);
    return system(cmd) == 0;
#else
    return symlink(target, link) == 0;
#endif
}

/* The trap the helper exists for: the PID-keyed tree an earlier run
 * left behind is gone before anything of this run lands in it. The
 * plant is best effort on purpose — a real stale tree may already hold
 * the directory this one would create, and that must not matter. */
static void test_prepare_wipes_the_inherited_tree(void)
{
    char stale[700], sub[700], deep[740];
    mkdir(test_scratch_dir(), 0755);
    under(stale, sizeof(stale), "stale.txt");
    ASSERT_EQ(put_file(stale, "an earlier run"), 0);
    under(sub, sizeof(sub), "sub");
    mkdir(sub, 0755);
    under(deep, sizeof(deep), "sub/leaf.txt");
    ASSERT_EQ(put_file(deep, "an earlier run"), 0);

    ASSERT_EQ(test_scratch_prepare(), 0);
    ASSERT_TRUE(gone(stale));
    ASSERT_TRUE(gone(deep));
    ASSERT_TRUE(is_dir(test_scratch_dir())); /* recreated, not just removed */
}

/* ...and only once: a binary that re-enters the scratch cwd mid-run
 * (test_mention_source does, after a fixture chdir) must not lose the
 * fixtures it just built. */
static void test_prepare_runs_once_per_process(void)
{
    char keep[700];
    under(keep, sizeof(keep), "keep.txt");
    ASSERT_EQ(put_file(keep, "this run"), 0);
    ASSERT_EQ(test_scratch_prepare(), 0);
    ASSERT_TRUE(!gone(keep));
}

static void test_wipe_removes_a_nested_tree(void)
{
    char tree[700], dir[740], file[780];
    under(tree, sizeof(tree), "wipe-tree");
    ASSERT_EQ(mkdir(tree, 0755), 0);
    under(dir, sizeof(dir), "wipe-tree/a");
    ASSERT_EQ(mkdir(dir, 0755), 0);
    under(dir, sizeof(dir), "wipe-tree/a/b");
    ASSERT_EQ(mkdir(dir, 0755), 0);
    under(file, sizeof(file), "wipe-tree/a/b/c.txt");
    ASSERT_EQ(put_file(file, "x"), 0);
    under(file, sizeof(file), "wipe-tree/top.txt");
    ASSERT_EQ(put_file(file, "x"), 0);

    ASSERT_TRUE(test_wipe_tree(tree));
    ASSERT_TRUE(gone(tree));
}

static void test_wipe_of_a_missing_path_is_success(void)
{
    char p[700];
    under(p, sizeof(p), "never-created");
    ASSERT_TRUE(gone(p));
    ASSERT_TRUE(test_wipe_tree(p));
    ASSERT_TRUE(gone(p));
}

static void test_wipe_removes_a_plain_file(void)
{
    char p[700];
    under(p, sizeof(p), "plain.txt");
    ASSERT_EQ(put_file(p, "x"), 0);
    ASSERT_TRUE(test_wipe_tree(p));
    ASSERT_TRUE(gone(p));
}

/* The one shape that could destroy what is not ours: a link, at the
 * root of the wipe or inside the tree, pointing at a directory
 * standing beside it. Both links go; the directory keeps its file. */
static void test_wipe_never_walks_a_link(void)
{
    char victim[700], keep[740], link[700], tree[700], inner[740];
    under(victim, sizeof(victim), "victim");
    ASSERT_EQ(mkdir(victim, 0755), 0);
    under(keep, sizeof(keep), "victim/keep.txt");
    ASSERT_EQ(put_file(keep, "not ours to delete"), 0);

    under(link, sizeof(link), "wipe-link");
    if (!make_link(link, victim)) {
        printf("  SKIP: no link support here\n");
        return;
    }
    ASSERT_TRUE(test_wipe_tree(link));
    ASSERT_TRUE(gone(link));
    ASSERT_TRUE(!gone(keep));

    under(tree, sizeof(tree), "wipe-inner");
    ASSERT_EQ(mkdir(tree, 0755), 0);
    under(inner, sizeof(inner), "wipe-inner/link");
    ASSERT_TRUE(make_link(inner, victim)); /* the first link made one */
    ASSERT_TRUE(test_wipe_tree(tree));
    ASSERT_TRUE(gone(tree));
    ASSERT_TRUE(!gone(keep));
}

int main(void)
{
    printf("test_scratch:\n");
    RUN_TEST(test_prepare_wipes_the_inherited_tree);
    RUN_TEST(test_prepare_runs_once_per_process);
    RUN_TEST(test_wipe_removes_a_nested_tree);
    RUN_TEST(test_wipe_of_a_missing_path_is_success);
    RUN_TEST(test_wipe_removes_a_plain_file);
    RUN_TEST(test_wipe_never_walks_a_link);
    TEST_SUMMARY();
}
