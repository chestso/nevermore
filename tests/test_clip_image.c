/* test_clip_image.c - clipboard helper selection and exit mapping
 * (src/clip_image.c).
 *
 * Pure C: the environment is injected and no clipboard is touched. The
 * scripts are pinned by selection (which leg won, and image/text
 * mode), not by their exact text — the host legs are proved on real
 * hosts.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "clip_image.h"
#include "test_helpers.h"

typedef struct
{
    const char *wayland;
    const char *display;
} FakeEnv;

static const char *fake_getenv(void *ud, const char *name)
{
    FakeEnv *e = ud;
    if (strcmp(name, "WAYLAND_DISPLAY") == 0)
        return e->wayland;
    if (strcmp(name, "DISPLAY") == 0)
        return e->display;
    return NULL;
}

static char *command_for(const FakeEnv *env, NmClipHost host, NmClipMode mode,
                         const char *override, const char *out,
                         const char **why)
{
    NmClipEnv ce = { fake_getenv, (void *)env };
    if (why)
        *why = NULL;
    return nm_clip_image_command(&ce, host, mode, override, out, why);
}

typedef struct
{
    const char *name;
    const char *wayland;
    const char *display;
    NmClipHost host;
    NmClipMode mode;
    const char *override;
    const char *want;
    const char *notwant;
} CmdCase;

static void check_case(const CmdCase *c)
{
    FakeEnv env = { c->wayland, c->display };
    const char *why = "unchanged";
    char *cmd = command_for(&env, c->host, c->mode, c->override,
                            "/tmp/nm-clip-out", &why);
    if (c->want) {
        if (!cmd || !strstr(cmd, c->want) ||
            (c->notwant && strstr(cmd, c->notwant)))
            fprintf(stderr, "  case: %s\n", c->name);
        ASSERT_NOT_NULL(cmd);
        ASSERT_TRUE(strstr(cmd, c->want) != NULL);
        if (c->notwant)
            ASSERT_TRUE(strstr(cmd, c->notwant) == NULL);
        free(cmd);
    } else {
        ASSERT_NULL(cmd);
        ASSERT_NOT_NULL(why);
        ASSERT_TRUE(*why != '\0');
    }
}

static void test_selection_table(void)
{
    static const CmdCase cases[] = {
        /* Wayland: wl-paste lists types; text is only in OR_TEXT. */
        { "wayland image", "wayland-0", NULL, NM_CLIP_POSIX,
          NM_CLIP_IMAGE_ONLY, NULL, "wl-paste", "text/uri-list" },
        { "wayland text", "wayland-0", NULL, NM_CLIP_POSIX,
          NM_CLIP_IMAGE_OR_TEXT, NULL, "text/uri-list", NULL },
        { "wayland text fallback", "wayland-0", NULL, NM_CLIP_POSIX,
          NM_CLIP_IMAGE_OR_TEXT, NULL, "--no-newline", NULL },
        /* X11: xclip lists TARGETS; xsel only serves text. */
        { "x11 image", NULL, ":0", NM_CLIP_POSIX, NM_CLIP_IMAGE_ONLY, NULL,
          "xclip", "xsel -bo" },
        { "x11 text", NULL, ":0", NM_CLIP_POSIX, NM_CLIP_IMAGE_OR_TEXT,
          NULL, "xsel -bo", NULL },
        { "x11 uri-list", NULL, ":0", NM_CLIP_POSIX, NM_CLIP_IMAGE_OR_TEXT,
          NULL, "text/uri-list", NULL },
        /* Wayland wins over X11 when both are advertised. */
        { "wayland before x11", "wayland-0", ":0", NM_CLIP_POSIX,
          NM_CLIP_IMAGE_ONLY, NULL, "wl-paste", "xclip" },
        /* macOS: osascript for the picture, pbpaste for text. */
        { "macos image", NULL, NULL, NM_CLIP_MACOS, NM_CLIP_IMAGE_ONLY,
          NULL, "osascript", "pbpaste" },
        { "macos text", NULL, NULL, NM_CLIP_MACOS, NM_CLIP_IMAGE_OR_TEXT,
          NULL, "pbpaste", NULL },
        { "macos png flavour", NULL, NULL, NM_CLIP_MACOS,
          NM_CLIP_IMAGE_ONLY, NULL, "PNGf", NULL },
        /* WSL: the Windows payload via wslpath/powershell.exe. */
        { "wsl image", NULL, NULL, NM_CLIP_WSL, NM_CLIP_IMAGE_ONLY, NULL,
          "powershell.exe", "GetFileDropList" },
        { "wsl text", NULL, NULL, NM_CLIP_WSL, NM_CLIP_IMAGE_OR_TEXT, NULL,
          "GetFileDropList", NULL },
        { "wsl path", NULL, NULL, NM_CLIP_WSL, NM_CLIP_IMAGE_ONLY, NULL,
          "wslpath -w", NULL },
        /* Windows: cmd's set prefix plus PowerShell. */
        { "windows image", NULL, NULL, NM_CLIP_WINDOWS, NM_CLIP_IMAGE_ONLY,
          NULL, "powershell -NoProfile -STA -Command", "GetFileDropList" },
        { "windows text", NULL, NULL, NM_CLIP_WINDOWS,
          NM_CLIP_IMAGE_OR_TEXT, NULL, "GetFileDropList", NULL },
        { "windows prefix", NULL, NULL, NM_CLIP_WINDOWS, NM_CLIP_IMAGE_ONLY,
          NULL, "set \"NM_CLIP_OUT=/tmp/nm-clip-out\" && ", NULL },
        /* The override wins over every host and env. */
        { "override", "wayland-0", ":0", NM_CLIP_POSIX,
          NM_CLIP_IMAGE_OR_TEXT, "my-helper --stdout", "my-helper --stdout",
          "wl-paste" },
        { "override windows prefix", NULL, NULL, NM_CLIP_WINDOWS,
          NM_CLIP_IMAGE_ONLY, "my-helper", "set \"NM_CLIP_OUT=", NULL },
        /* auto and empty are "none": the built-in selection runs. */
        { "auto falls through", "wayland-0", NULL, NM_CLIP_POSIX,
          NM_CLIP_IMAGE_OR_TEXT, "auto", "wl-paste", NULL },
        { "empty falls through", "wayland-0", NULL, NM_CLIP_POSIX,
          NM_CLIP_IMAGE_ONLY, "", "wl-paste", NULL },
        /* off is the caller's rule; this module only sees an override. */
        { "off is not handled here", "wayland-0", NULL, NM_CLIP_POSIX,
          NM_CLIP_IMAGE_ONLY, "off", "off", "wl-paste" },
        /* Nothing applies: POSIX with neither display variable. */
        { "nothing posix", NULL, NULL, NM_CLIP_POSIX, NM_CLIP_IMAGE_ONLY,
          NULL, NULL, NULL },
        { "nothing posix with empty env", "", "", NM_CLIP_POSIX,
          NM_CLIP_IMAGE_OR_TEXT, NULL, NULL, NULL },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
        check_case(&cases[i]);
}

static void test_out_path_quoting(void)
{
    FakeEnv wayland = { "wayland-0", NULL };
    const char *why = NULL;
    char *cmd = command_for(&wayland, NM_CLIP_POSIX, NM_CLIP_IMAGE_ONLY,
                            NULL, "/tmp/a b'c", &why);
    ASSERT_NOT_NULL(cmd);
    ASSERT_TRUE(strstr(cmd, "NM_CLIP_OUT='/tmp/a b'\\''c'; "
                            "export NM_CLIP_OUT; ") != NULL);
    free(cmd);

    FakeEnv none = { NULL, NULL };
    cmd = command_for(&none, NM_CLIP_WINDOWS, NM_CLIP_IMAGE_ONLY, NULL,
                      "C:\\Temp\\a b'c.png", &why);
    ASSERT_NOT_NULL(cmd);
    ASSERT_TRUE(strstr(cmd, "set \"NM_CLIP_OUT=C:\\Temp\\a b'c.png\" && ") !=
                NULL);
    free(cmd);

    cmd = command_for(&none, NM_CLIP_WSL, NM_CLIP_IMAGE_ONLY, NULL,
                      "/tmp/x y", &why);
    ASSERT_NOT_NULL(cmd);
    ASSERT_TRUE(strstr(cmd, "NM_CLIP_OUT='/tmp/x y'; "
                            "export NM_CLIP_OUT; ") != NULL);
    free(cmd);

    /* The override rides behind the same prefix so $NM_CLIP_OUT works. */
    cmd = command_for(&wayland, NM_CLIP_POSIX, NM_CLIP_IMAGE_ONLY,
                      "my-helper \"$NM_CLIP_OUT\"", "/tmp/x y", &why);
    ASSERT_NOT_NULL(cmd);
    ASSERT_TRUE(strstr(cmd, "NM_CLIP_OUT='/tmp/x y'; "
                            "export NM_CLIP_OUT; my-helper") != NULL);
    free(cmd);
}

static void test_exit_mapping(void)
{
    struct
    {
        int code;
        NmClipResult image_only;
        NmClipResult or_text;
    } cases[] = {
        { 0, NM_CLIP_RES_IMAGE, NM_CLIP_RES_IMAGE },
        { 3, NM_CLIP_RES_NONE, NM_CLIP_RES_NONE },
        { 4, NM_CLIP_RES_NONE, NM_CLIP_RES_TEXT },
        { 127, NM_CLIP_RES_MISSING, NM_CLIP_RES_MISSING },
        { 1, NM_CLIP_RES_FAILED, NM_CLIP_RES_FAILED },
        { 2, NM_CLIP_RES_FAILED, NM_CLIP_RES_FAILED },
        { -9, NM_CLIP_RES_FAILED, NM_CLIP_RES_FAILED },
        { 137, NM_CLIP_RES_FAILED, NM_CLIP_RES_FAILED },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        ASSERT_EQ(nm_clip_image_result(cases[i].code, NM_CLIP_IMAGE_ONLY),
                  cases[i].image_only);
        ASSERT_EQ(nm_clip_image_result(cases[i].code, NM_CLIP_IMAGE_OR_TEXT),
                  cases[i].or_text);
    }
}

static void test_missing_hints(void)
{
    FakeEnv wayland = { "wayland-0", NULL };
    FakeEnv x11 = { NULL, ":0" };
    NmClipEnv wenv = { fake_getenv, &wayland };
    NmClipEnv xenv = { fake_getenv, &x11 };
    NmClipEnv none = { NULL, NULL };

    const char *h = nm_clip_image_missing_hint(NM_CLIP_POSIX, &wenv);
    ASSERT_NOT_NULL(h);
    ASSERT_TRUE(strstr(h, "wl-clipboard") != NULL);

    h = nm_clip_image_missing_hint(NM_CLIP_POSIX, &xenv);
    ASSERT_NOT_NULL(h);
    ASSERT_TRUE(strstr(h, "xclip") != NULL);

    /* Both advertised: the Wayland leg is the one that ran. */
    FakeEnv both = { "wayland-0", ":0" };
    NmClipEnv benv = { fake_getenv, &both };
    h = nm_clip_image_missing_hint(NM_CLIP_POSIX, &benv);
    ASSERT_NOT_NULL(h);
    ASSERT_TRUE(strstr(h, "wl-clipboard") != NULL);

    h = nm_clip_image_missing_hint(NM_CLIP_MACOS, &none);
    ASSERT_TRUE(strstr(h, "osascript") != NULL);
    h = nm_clip_image_missing_hint(NM_CLIP_WINDOWS, &none);
    ASSERT_TRUE(strstr(h, "powershell") != NULL);
}

static void test_host_is_known(void)
{
    NmClipHost h = nm_clip_image_host();
    ASSERT_TRUE(h == NM_CLIP_POSIX || h == NM_CLIP_WINDOWS ||
                h == NM_CLIP_MACOS || h == NM_CLIP_WSL);
}

int main(void)
{
    printf("test_clip_image:\n");
    RUN_TEST(test_selection_table);
    RUN_TEST(test_out_path_quoting);
    RUN_TEST(test_exit_mapping);
    RUN_TEST(test_missing_hints);
    RUN_TEST(test_host_is_known);
    TEST_SUMMARY();
}
