/* clip_temp.c - the clipboard temp file (see clip_temp.h). */

#include "clip_temp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <unistd.h>
#endif

int nm_clip_temp_create(char *out, size_t cap)
{
    if (!out || cap == 0)
        return -1;
#ifdef _WIN32
    wchar_t dir[MAX_PATH + 2];
    if (GetTempPathW(MAX_PATH + 1, dir) == 0)
        return -1;
    for (unsigned i = 0; i < 100; i++) {
        unsigned r = (unsigned)GetTickCount() ^
                     ((unsigned)GetCurrentProcessId() << 16) ^
                     (i * 2654435761u);
        wchar_t path[MAX_PATH + 2];
        if (_snwprintf(path, MAX_PATH + 2, L"%snevermore-clip-%06x.tmp",
                       dir, r & 0xffffffu) < 0)
            return -1;
        HANDLE h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                               CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY, NULL);
        if (h == INVALID_HANDLE_VALUE)
            continue;
        CloseHandle(h);
        if (WideCharToMultiByte(CP_UTF8, 0, path, -1, out, (int)cap, NULL,
                                NULL) <= 0) {
            DeleteFileW(path);
            out[0] = '\0';
            return -1;
        }
        return 0;
    }
    return -1;
#else
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !*tmp)
        tmp = "/tmp";
    size_t tl = strlen(tmp);
    int slash = !(tl > 0 && tmp[tl - 1] == '/');
    static const char name[] = "nevermore-clip-XXXXXX";
    if (tl + (size_t)slash + sizeof(name) > cap)
        return -1;
    snprintf(out, cap, "%s%s%s", tmp, slash ? "/" : "", name);
    int fd = mkstemp(out);
    if (fd < 0) {
        out[0] = '\0';
        return -1;
    }
    close(fd);
    return 0;
#endif
}

int nm_clip_temp_write(const void *bytes, size_t len, char *out, size_t cap)
{
    if (nm_clip_temp_create(out, cap) != 0)
        return -1;
    FILE *f = fopen(out, "wb");
    if (!f) {
        nm_clip_temp_remove(out);
        out[0] = '\0';
        return -1;
    }
    int ok = len == 0 || fwrite(bytes, 1, len, f) == len;
    if (fclose(f) != 0)
        ok = 0;
    if (!ok) {
        nm_clip_temp_remove(out);
        out[0] = '\0';
        return -1;
    }
    return 0;
}

void nm_clip_temp_remove(const char *path)
{
    if (path && *path)
        remove(path);
}
