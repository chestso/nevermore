/* transcript_md.c - the transcript's markdown serializer (see
 * transcript_md.h). One pass over the record's entries, in append
 * order: no buffering of a whole file and no second copy of the text. */

#include <stdio.h>
#include <string.h>

#include "colors.h"      /* NmSgrRole — the record's role vocabulary */
#include "image_bytes.h" /* NmImageFormat */
#include "transcript_md.h"

/* Write `text` with every one of its physical lines prefixed. The
 * prefix applies to the FIRST line too (a blockquote's `> `, the elbow's
 * spaces). A text with a single line gets no trailing newline of its own
 * here; the caller's entry terminator does that. */
static void put_prefixed(FILE *f, const char *prefix, const char *text)
{
    const char *p = text;
    for (;;) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        fputs(prefix, f);
        fwrite(p, 1, len, f);
        if (!nl)
            return;
        fputc('\n', f);
        p = nl + 1;
        if (!*p) /* the text ended with a newline: no phantom line */
            return;
    }
}

/* One entry is one unit of output; `text` never carries its own
 * terminator beyond the model's own newlines. */
static void put_line(FILE *f, const char *text)
{
    fputs(text, f);
    size_t len = strlen(text);
    if (len == 0 || text[len - 1] != '\n')
        fputc('\n', f);
}

int nm_transcript_write_markdown(const NmTranscript *t, const char *path,
                                 char *err, size_t err_cap)
{
    if (err && err_cap)
        err[0] = '\0';
    if (!t || !path || !*path) {
        if (err && err_cap)
            snprintf(err, err_cap, "transcript: no record to write");
        return -1;
    }
    FILE *f = fopen(path, "wb");
    if (!f) {
        if (err && err_cap)
            snprintf(err, err_cap, "transcript: cannot write %s", path);
        return -1;
    }

    fputs("# nevermore transcript\n\n", f);

    size_t n = nm_transcript_len(t);
    for (size_t i = 0; i < n; i++) {
        const NmTrEntry *e = nm_transcript_get(t, i);
        const char *text = e->text ? e->text : "";
        switch (e->kind) {
        case NM_TR_SUBMIT:
            /* The user's own line: quoted, so its markdown can never be
             * mistaken for the transcript's structure. The first line
             * carries the prompt glyph. */
            if (!*text) {
                fputs(">\n\n", f);
                break;
            }
            {
                const char *nl = strchr(text, '\n');
                size_t len = nl ? (size_t)(nl - text) : strlen(text);
                fputs("> **\xe2\x9d\xaf** ", f); /* ❯ */
                fwrite(text, 1, len, f);
                fputc('\n', f);
                if (nl && nl[1])
                    put_prefixed(f, "> ", nl + 1);
            }
            fputc('\n', f);
            break;
        case NM_TR_RUN:
            /* The model's speech: markdown already, written as it
             * arrived. The entry's own paragraph break is added only
             * when the model's text did not carry one (a trailing
             * "\n\n" IS the break). */
            put_line(f, text);
            {
                size_t len = strlen(text);
                int blank = len >= 2 && text[len - 1] == '\n' &&
                            text[len - 2] == '\n';
                if (!blank)
                    fputc('\n', f);
            }
            break;
        case NM_TR_SYS:
            if (!e->text) {
                fputc('\n', f); /* the record's separator row */
                break;
            }
            if (e->role == (int)NM_SGR_ERROR)
                fputs("> **error:** ", f);
            else if (e->role == (int)NM_SGR_REMINDER)
                fputs("> **reminder:** ", f);
            put_line(f, text);
            break;
        case NM_TR_TOOL_ROW:
            /* The panel: the elbow is a FLAG, so the file spells it in
             * its own shape — the first row's connector, then the same
             * width of indent, and the failed call's lead. */
            fputs("> ", f);
            fputs((e->flags & NM_TRF_FIRST) ? "  \xe2\x95\xb0\xe2\x94\x80 "
                                            : "     ",
                  f);
            if ((e->flags & NM_TRF_FIRST) && (e->flags & NM_TRF_FAILED))
                fputs("error: ", f);
            put_line(f, text);
            break;
        case NM_TR_SHELL:
            /* Verbatim, SGR included: the child's bytes ARE the record.
             * The fence keeps them from being read as the transcript's
             * own markdown. */
            fputs("```text\n", f);
            put_line(f, text);
            fputs("```\n", f);
            break;
        case NM_TR_IMAGE:
            const char *fmt = "image";
            switch (e->image_format) {
            case NM_IMAGE_FMT_PNG:
                fmt = "PNG";
                break;
            case NM_IMAGE_FMT_JPEG:
                fmt = "JPEG";
                break;
            case NM_IMAGE_FMT_GIF:
                fmt = "GIF";
                break;
            }
            fprintf(f, "![%s](attachment \xe2\x80\x94 /image save %ld) ",
                    e->alt, e->image_id);
            fprintf(f, "\xe2\x80\x94 %s %dx%d, %zu B", fmt, e->image_w,
                    e->image_h, e->image_bytes);
            if (e->image_spec_done && e->image_reason[0])
                fprintf(f, " (shown as a marker: %s)", e->image_reason);
            fputc('\n', f);
            break;
        }
    }

    if (ferror(f)) {
        fclose(f);
        remove(path);
        if (err && err_cap)
            snprintf(err, err_cap, "transcript: write failed for %s", path);
        return -1;
    }
    if (fclose(f) != 0) {
        remove(path);
        if (err && err_cap)
            snprintf(err, err_cap, "transcript: write failed for %s", path);
        return -1;
    }
    return 0;
}
