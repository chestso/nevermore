/* conf.c - central configuration: user file + runtime shadow layer
 *
 * See conf.h for the contract, the precedence table and the grammar.
 * Character-level scans throughout (the authinfo.c tokenizer family):
 * no regex, no quoting, no per-line allocation.
 *
 * Memory model: the file bytes are read into one reused scratch buffer
 * (bounded: a config larger than NM_CONFIG_MAX is a misconfiguration);
 * values live in a fixed per-key slot table rebuilt per load. The
 * rewrite serializes into one reused buffer (grown geometrically, never
 * per change) and writes tmp + rename, so a crash can never leave a
 * half-written shadow.
 *
 * The key table lives in the NmConfig object; one config per process
 * (main.c loads exactly one, tests load one per test).
 */

#include "conf.h"

#include "json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The built-in defaults come from the modules that own the values
 * (the agent's round cap, the transport's connect budget, the tool's
 * SearXNG endpoint), so there is exactly one spelling of each. A drift
 * test pins the two sides. */
#include "agent.h"     /* NM_AGENT_DEFAULT_MAX_ROUNDS */
#include "tools.h"     /* NM_WEBSEARCH_DEFAULT_URL */
#include "transport.h" /* NM_CONNECT_ATTEMPT_MS */

#define NM_STR_(x) #x
#define NM_STR(x)  NM_STR_(x)

#ifdef _WIN32
#include <windows.h>
#else
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#endif

/* 16 KiB cap: a config file larger than that is a misconfiguration.
 * Truncation lands inside a line, which the scanner reads as the end
 * of input — silent and safe. */
#define NM_CONFIG_MAX  16384
#define NM_CONFIG_LINE 2048
#define NM_CONFIG_VAL  1024
#define NM_CONFIG_PATH 4096

/* The key vocabulary with its environment spelling, built-in default
 * and the user-facing words (what the knob does, which values it
 * takes) — the ONE declaration init_keys, nm_config_default,
 * nm_config_key_at, nm_config_env_name, nm_config_key_desc and
 * nm_config_key_values all read. The default text is a stringized
 * macro where a module owns the value. The `vals` text restates the
 * branch of normalize_value that actually enforces the grammar —
 * never looser, never wider (the refusal and the /config card quote
 * it, so a drift would lie on every error message). The table sits ABOVE
 * struct NmConfig on purpose: keys[] is sized from it, so the count stays
 * DERIVED (below), never typed — a row added or dropped cannot desync it.
 */
static const struct
{
    const char *name;
    const char *env;
    const char *def;  /* NULL = no built-in default */
    const char *desc; /* one line: what the knob does */
    const char *vals; /* the accepted grammar, user's terms */
} KEYS[] = {
    /* provider HAS a built-in default: it is the active-provider source
     * the scoped `model.<provider>` lookup keys on, so it must always
     * resolve (main.c used to hardcode the same fallback). */
    { NM_CFG_KEY_PROVIDER, "NEVERMORE_PROVIDER", "ollama:local",
      "the provider this run resolves and sends to",
      "a provider name; set with /provider" },
    /* There is deliberately NO `model` entry: the model is a scoped key
     * (`model.<provider>`) plus the run-level overrides -m /
     * $NEVERMORE_MODEL, never a plain key (see conf.h). */
    { NM_CFG_KEY_ROUNDS, "NEVERMORE_MAX_ROUNDS",
      NM_STR(NM_AGENT_DEFAULT_MAX_ROUNDS),
      "max tool rounds one request may spend",
      "whole number >= 1; 0 refused" },
    /* The two echo knobs default to `all`: the copies ride back unless
     * the user says otherwise (the provider's own declaration still
     * fills the default where it has one — see agent.c). */
    { NM_CFG_KEY_REASONING_ECHO, "NEVERMORE_REASONING_ECHO", "all",
      "re-send assistant thinking traces to the model",
      "off|tools|all (on/off spellings still parse)" },
    { NM_CFG_KEY_SIGNATURE_ECHO, "NEVERMORE_SIGNATURE_ECHO", "all",
      "re-send signature traces to the model",
      "off|tools|all (on/off spellings still parse)" },
    { NM_CFG_KEY_TIMEOUT, "NEVERMORE_TIMEOUT_MS",
      NM_STR(NM_AGENT_DEFAULT_TIMEOUT_MS),
      "one whole request's ceiling",
      "milliseconds, or off = no limit" },
    { NM_CFG_KEY_CONNECT_TIMEOUT, "NEVERMORE_CONNECT_TIMEOUT_MS",
      NM_STR(NM_CONNECT_ATTEMPT_MS),
      "one TCP connect attempt's ceiling",
      "milliseconds (whole number >= 1)" },
    { NM_CFG_KEY_HANDSHAKE_TIMEOUT, "NEVERMORE_HANDSHAKE_TIMEOUT_MS",
      NM_STR(NM_HANDSHAKE_TIMEOUT_MS),
      "the TLS handshake's ceiling",
      "milliseconds, or off = no limit" },
    { NM_CFG_KEY_FAMILY_SKIP, "NEVERMORE_CONNECT_FAMILY_SKIP", "off",
      "skip a family after connect errors", "on|off" },
    { NM_CFG_KEY_SKIP_FAMILIES, "NEVERMORE_CONNECT_SKIP_FAMILIES",
      "none", "which families family_skip skips",
      "none, or ipv4[+ipv6]" },
    { NM_CFG_KEY_SEARXNG, "NEVERMORE_SEARXNG_URL",
      NM_WEBSEARCH_DEFAULT_URL,
      "the SearXNG instance web search queries", "a URL, verbatim" },
    { NM_CFG_KEY_SEARXNG_ENABLED, "NEVERMORE_SEARXNG_ENABLED", "on",
      "web search on/off (self-disables on probe fail)", "on|off" },
    { NM_CFG_KEY_SEARXNG_TIMEOUT, "NEVERMORE_SEARXNG_TIMEOUT_MS",
      NM_STR(NM_WEBSEARCH_DEFAULT_TIMEOUT_MS),
      "the web-search request's ceiling",
      "milliseconds (whole number >= 1)" },
    { NM_CFG_KEY_RUN_COMMAND_TIMEOUT, "NEVERMORE_RUN_COMMAND_TIMEOUT_MS",
      NM_STR(NM_RUN_COMMAND_TIMEOUT_MS_DEFAULT),
      "the run_command tool's ceiling",
      "milliseconds, or off = no limit" },
    { NM_CFG_KEY_POLL_TIMEOUT, "NEVERMORE_POLL_TIMEOUT_MS",
      NM_STR(NM_POLL_TIMEOUT_MS_DEFAULT),
      "the poll worker's wait", "milliseconds (off refused)" },
    { NM_CFG_KEY_LOGIN_SHELL, "NEVERMORE_LOGIN_SHELL", "off",
      "run ! commands under a login shell", "on|off" },
    { NM_CFG_KEY_KBD, "NEVERMORE_KBD", "auto",
      "keyboard protocol tier", "auto|on|off (kitty = on, legacy = off)" },
    { NM_CFG_KEY_COLOR, "NEVERMORE_COLOR", "auto",
      "which color table to paint from",
      "auto|16|rgb (truecolor/ansi fold in)" },
    /* The served-by line's own key: a terminal-only notice, gated
     * separately. */
    { NM_CFG_KEY_SERVED_NOTICE, "NEVERMORE_SERVED_NOTICE", "on",
      "show the served-by notice", "on|off" },
    { NM_CFG_KEY_SKILLS, "NEVERMORE_SKILLS", "on",
      "discover and offer skills", "on|off" },
    /* The sampling knobs have NO built-in default: unset is the value
     * that keeps the field off the request (the provider's own default
     * rules), which is what every build did before these keys existed.
     * A `def` of NULL is also what /config prints as `-`. */
    { NM_CFG_KEY_TEMPERATURE, "NEVERMORE_TEMPERATURE", NULL,
      "sampling temperature (off the request when unset)",
      "decimal 0..2, at most 9 fraction digits, e.g. 0.7" },
    { NM_CFG_KEY_MAX_TOKENS, "NEVERMORE_MAX_TOKENS", NULL,
      "output token cap (off the request when unset)",
      "whole number >= 1" },
    { NM_CFG_KEY_IMAGE_LIVE, "NEVERMORE_IMAGE_LIVE", "1",
      "live-image attach round budget",
      "whole number >= 1, or off (0 refused)" },
    { NM_CFG_KEY_CREDITS_TTL, "NEVERMORE_CREDITS_TTL_MS", "300000",
      "how long the credits line is reused",
      "milliseconds >= 1000, or off" },
    /* Appended, never inserted: the vocabulary is a stable list
     * (test_config pins every index), so a new key joins the end. */
    { NM_CFG_KEY_MENTIONS, "NEVERMORE_MENTIONS", "on",
      "resolve @file mentions into the prompt", "on|off" },
    { NM_CFG_KEY_SHELL_MODE, "NEVERMORE_SHELL_MODE", "on",
      "the ! shell mode", "on|off" },
    { NM_CFG_KEY_KEEPALIVE, "NEVERMORE_KEEPALIVE", "on",
      "TCP keepalive on pooled sockets", "on|off" },
    { NM_CFG_KEY_KEEPALIVE_IDLE, "NEVERMORE_KEEPALIVE_IDLE_MS",
      NM_STR(NM_KEEPALIVE_IDLE_MS),
      "keepalive idle time", "milliseconds (off refused)" },
    /* Appended with the generic tool-worker change. The indices are
     * the repo's own (the vocabulary walk, the pinned key_at rows):
     * config FILES store names, so a removed row only renumbers those
     * readers — `spinner_ramp`'s drop did exactly that, once. */
    { NM_CFG_KEY_TOOL_TIMEOUT, "NEVERMORE_TOOL_TIMEOUT_MS",
      NM_STR(NM_TOOL_TIMEOUT_MS_DEFAULT),
      "the tool worker's ceiling", "milliseconds, or off = no limit" },
    { NM_CFG_KEY_CLIPBOARD_IMAGE_CMD, "NEVERMORE_CLIPBOARD_IMAGE_CMD",
      "auto", "the clipboard reader behind Ctrl+V, Alt+V and /image paste",
      "auto|off, or a command writing $NM_CLIP_OUT (0 image, 4 text, "
      "3 none)" },
    { NM_CFG_KEY_TERMINAL_CLIPBOARD, "NEVERMORE_TERMINAL_CLIPBOARD",
      "auto", "terminal clipboard paste events (OSC 5522)", "auto|off" },
    { NM_CFG_KEY_WEB_FETCH_TIMEOUT, "NEVERMORE_WEB_FETCH_TIMEOUT_MS",
      NM_STR(NM_WEBFETCH_DEFAULT_TIMEOUT_MS),
      "the web_fetch request's ceiling",
      "milliseconds (whole number >= 1)" },
    { NM_CFG_KEY_WEB_FETCH_ALLOW_PRIVATE, "NEVERMORE_WEB_FETCH_ALLOW_PRIVATE",
      "off", "let web_fetch reach non-public addresses", "on|off" },
    { NM_CFG_KEY_WEB_FETCH_MAX_OUTPUT, "NEVERMORE_WEB_FETCH_MAX_OUTPUT",
      NM_STR(NM_WEBFETCH_DEFAULT_MAX_OUTPUT),
      "the web_fetch output body budget", "bytes (whole number >= 1)" },
};

#define NM_CFG_NKEYS ((int)(sizeof(KEYS) / sizeof(KEYS[0])))

/* The scoped-key pool: `<base>.<provider>` is a family, not a fixed
 * list, and FOUR bases live in it — `model`, `routing`, `tier` and
 * `max_price` — times the registry cap (NM_PROVIDER_MAX, 16). Only the
 * two PERSISTED layers have a scoped spelling (-m and $NEVERMORE_MODEL
 * are run-level overrides, bound to the resolved provider, never
 * stored), so a fixed table suffices; but the cap is
 * a DATA-LOSS boundary, not a scratch limit: past it the loader drops
 * the overflow with a warning, and a real config (a model for a few
 * providers plus one provider's three knobs) reaches 9-12. 32 holds a
 * full knob set for every provider with room to spare. */
#define NM_CFG_NSCOPED 32

typedef struct
{
    const char *name;
    const char *env;
    const char *def; /* built-in default text, NULL = none */
    char user[NM_CONFIG_VAL];
    char shadow[NM_CONFIG_VAL];
    char env_v[NM_CONFIG_VAL];
    char cli[NM_CONFIG_VAL];
    char runtime[NM_CONFIG_VAL];
} CfgKey;

/* A provider-scoped key (`model.<provider>`): the plain key's user and
 * shadow spellings, per provider. The scoped pool lives beside the
 * fixed key table; nm_config_scoped_key_at lists the SET ones. */
typedef struct
{
    char name[NM_CFG_SCOPED_KEY]; /* "model.<provider>" */
    char user[NM_CONFIG_VAL];
    char shadow[NM_CONFIG_VAL];
} CfgScoped;

struct NmConfig
{
    CfgKey keys[NM_CFG_NKEYS];
    CfgScoped scoped[NM_CFG_NSCOPED];
    int n_scoped;
    char user_path[NM_CONFIG_PATH];
    char shadow_path[NM_CONFIG_PATH];
    int user_present;
    int shadow_count;
    /* The run-level model overrides (-m and $NEVERMORE_MODEL): the CLI
     * and environment layers of ONE provider's model, bound after the
     * provider layers are set (nm_config_bind_model). Empty scope = no
     * override. */
    char model_cli[NM_CONFIG_VAL];
    char model_env[NM_CONFIG_VAL];
    char model_scope[NM_CFG_SCOPED_KEY];
    /* Reused rewrite scratch (serialization). */
    char *out;
    size_t out_cap;
};

/* Path overrides (test seam). Process-global: the paths are a process
 * property, and a test overrides them before nm_config_load. */
static char g_user_override[NM_CONFIG_PATH];
static char g_shadow_override[NM_CONFIG_PATH];

/* The process-global store the machinery reads (see conf.h).
 * main.c installs it; tests install a scratch one (or leave it NULL
 * for built-in defaults). */
static NmConfig *g_store;

void nm_config_set_store(NmConfig *c) { g_store = c; }
NmConfig *nm_config_store(void) { return g_store; }

/* ---------------------------------------------------------------- */
/* Key table / validation                                            */
/* ---------------------------------------------------------------- */

/* The vocabulary table (KEYS[]) and the derived NM_CFG_NKEYS live above
 * struct NmConfig — keys[] is sized from the table, so the count can never
 * drift from it. What follows is what reads them. */

static void init_keys(NmConfig *c)
{
    for (int i = 0; i < NM_CFG_NKEYS; i++) {
        CfgKey *k = &c->keys[i];
        memset(k, 0, sizeof(*k));
        k->name = KEYS[i].name;
        k->env = KEYS[i].env;
        k->def = KEYS[i].def;
    }
}

static CfgKey *key_by_name(NmConfig *c, const char *name)
{
    if (!c || !name || !*name)
        return NULL;
    for (int i = 0; i < NM_CFG_NKEYS; i++) {
        if (strcmp(c->keys[i].name, name) == 0)
            return &c->keys[i];
    }
    return NULL;
}

/* ---------------------------------------------------------------- */
/* Provider-scoped keys (`<base>.<provider>`)                        */
/* ---------------------------------------------------------------- */

/* The scoped bases, in the order /config and the hints name them. The
 * first is the model MEMORY; the other three are a provider's pricing
 * and routing vocabulary (see conf.h). */
static const char *const SCOPED_BASES[] = {
    NM_CFG_KEY_MODEL, NM_CFG_KEY_ROUTING, NM_CFG_KEY_TIER,
    NM_CFG_KEY_MAX_PRICE, NULL
};

static int scoped_base_ok(const char *base)
{
    if (!base || !*base)
        return 0;
    for (size_t i = 0; SCOPED_BASES[i]; i++)
        if (strcmp(base, SCOPED_BASES[i]) == 0)
            return 1;
    return 0;
}

/* Is `name` a scoped key `<base>.<provider>`, with `base` one of the
 * scoped bases and `<provider>` a name the registry knows? Fills
 * `base` / `provider` when asked. The provider check goes through the
 * SAME validator hook `provider =` uses, so a scoped key can never
 * name a provider that does not exist. */
static int scoped_split(const char *name, char *base, size_t base_cap,
                        char *provider, size_t prov_cap)
{
    if (!name || !*name)
        return 0;
    const char *dot = strchr(name, '.');
    if (!dot || dot == name || !dot[1])
        return 0;
    size_t blen = (size_t)(dot - name);
    if (blen >= NM_CFG_SCOPED_KEY)
        return 0;
    char b[NM_CFG_SCOPED_KEY];
    memcpy(b, name, blen);
    b[blen] = '\0';
    if (!scoped_base_ok(b))
        return 0; /* not a scoped base */
    const char *prov = dot + 1;
    if (!nm_config_valid_provider(prov))
        return 0;
    if (base && base_cap)
        snprintf(base, base_cap, "%s", b);
    if (provider && prov_cap)
        snprintf(provider, prov_cap, "%s", prov);
    return 1;
}

int nm_config_scoped_key_ok(const char *key)
{
    return scoped_split(key, NULL, 0, NULL, 0);
}

/* The scoped slot for `base` + `provider`, or NULL when it was never
 * set. */
static CfgScoped *scoped_find_bs(const NmConfig *c, const char *base,
                                 const char *provider)
{
    if (!c || !base || !*base || !provider || !*provider)
        return NULL;
    size_t bl = strlen(base), pl = strlen(provider);
    if (bl + 1 + pl >= NM_CFG_SCOPED_KEY)
        return NULL; /* not a name the store could hold */
    char want[NM_CFG_SCOPED_KEY];
    memcpy(want, base, bl);
    want[bl] = '.';
    memcpy(want + bl + 1, provider, pl + 1);
    for (int i = 0; i < c->n_scoped; i++)
        if (strcmp(c->scoped[i].name, want) == 0)
            return (CfgScoped *)&c->scoped[i];
    return NULL;
}

/* The scoped slot holding the exact key `name` (the /config listing and
 * a scoped resolve both carry the full spelling). */
static CfgScoped *scoped_find_name(const NmConfig *c, const char *name)
{
    if (!c || !name)
        return NULL;
    for (int i = 0; i < c->n_scoped; i++)
        if (strcmp(c->scoped[i].name, name) == 0)
            return (CfgScoped *)&c->scoped[i];
    return NULL;
}

/* Find or create the slot for `base` + `provider`; NULL when the pool
 * is full (a misconfiguration, warned at the point of use). */
static CfgScoped *scoped_get_or_create(NmConfig *c, const char *base,
                                       const char *provider)
{
    CfgScoped *s = scoped_find_bs(c, base, provider);
    if (s)
        return s;
    if (c->n_scoped >= NM_CFG_NSCOPED)
        return NULL;
    size_t bl = strlen(base), pl = strlen(provider);
    if (bl + 1 + pl >= NM_CFG_SCOPED_KEY)
        return NULL; /* a spelling the pool cannot hold */
    s = &c->scoped[c->n_scoped++];
    memset(s, 0, sizeof(*s));
    memcpy(s->name, base, bl);
    s->name[bl] = '.';
    memcpy(s->name + bl + 1, provider, pl + 1);
    return s;
}

const char *nm_config_scoped_key_at(const NmConfig *c, size_t i)
{
    if (!c)
        return NULL;
    size_t seen = 0;
    for (int j = 0; j < c->n_scoped; j++) {
        if (!c->scoped[j].user[0] && !c->scoped[j].shadow[0])
            continue;
        if (seen++ == i)
            return c->scoped[j].name;
    }
    return NULL;
}

int nm_config_no_model_hint(const char *provider, char *out, size_t cap)
{
    const char *p = provider && *provider ? provider : "?";
    return snprintf(out, cap,
                    "no model for provider '%s' — set one with -m, "
                    "$NEVERMORE_MODEL, '%s.%s = <id>' in %s, or /model in "
                    "the TUI",
                    p, NM_CFG_KEY_MODEL, p, nm_config_user_path());
}

/* The provider-name validator: installed by main.c (the registry is a
 * different TU, and the unit test must not have to link it). No hook =
 * any non-empty name. */
static int (*g_provider_validator)(const char *name);

void nm_config_set_provider_validator(int (*fn)(const char *name))
{
    g_provider_validator = fn;
}

int nm_config_valid_provider(const char *name)
{
    if (!name || !*name)
        return 0;
    if (g_provider_validator)
        return g_provider_validator(name);
    return 1;
}

/* Plain positive decimal, 0 refused: the shape `rounds` and
 * `connect_timeout` share (a zero budget would fail every connect; a
 * zero tool-round cap is meaningless). Clamped by nm_config_get_int. */
int nm_config_valid_positive_int(const char *value)
{
    if (!value || !*value)
        return 0;
    int v = 0;
    for (const char *p = value; *p; p++) {
        if (*p < '0' || *p > '9' || v > 100000)
            return 0;
        v = v * 10 + (*p - '0');
    }
    return v > 0;
}

/* The `rounds` spelling of the shared positive-int shape (kept as its
 * own name because the key vocabulary reads better for it). */
int nm_config_valid_rounds(const char *value)
{
    return nm_config_valid_positive_int(value);
}

/* The `image_live` value space: a positive decimal (the number of
 * requests an image rides) or `off` (every request carries the image).
 * `0` is refused — an image that never rides is a broken image, and a
 * silent "0" would read as "the image is gone" rather than as a
 * refusal. The `off` spelling is the one non-numeric value, so it
 * needs its own test (duration_off's shape, read here so this file
 * owns the vocabulary). */
static int image_live_off(const char *value)
{
    return value && (value[0] == 'o' || value[0] == 'O') &&
           (value[1] == 'f' || value[1] == 'F') &&
           (value[2] == 'f' || value[2] == 'F') && value[3] == '\0';
}

int nm_config_image_live_canon(const char *value, char *out, size_t cap)
{
    if (image_live_off(value)) {
        snprintf(out, cap, "off");
        return 1;
    }
    /* A positive decimal, spelled verbatim: the count is the value, and
     * there is no fraction or sign to normalize. */
    if (nm_config_valid_positive_int(value)) {
        snprintf(out, cap, "%s", value);
        return 1;
    }
    return 0;
}

int nm_config_valid_image_live(const char *value)
{
    char tmp[32];
    return nm_config_image_live_canon(value, tmp, sizeof(tmp));
}

/* The `temperature` grammar and its canonical form, in one hand-rolled
 * scan — no regex, no strtod, so the value is locale-independent by
 * construction (a comma decimal point is not the JSON the wire wants):
 *
 *   value = 1*8 DIGIT [ '.' 1*9 DIGIT ]      with 0 <= value <= 2
 *
 * The bound is the OpenAI-compatible range the gateways publish
 * (docs/OPENROUTER-API.md's request table). `2.1` and `3` are REFUSED rather
 * than clamped: the upstream 400s on them, and a refusal that names the
 * key beats a silent rewrite of what the user typed. `0` is a real
 * value (greedy decoding), so "not set" is spelled by the key being
 * absent, never by a value of zero.
 *
 * `out` (when given) receives the canonical spelling — leading zeros
 * gone, trailing fraction zeros gone, so "00.500" is "0.5" and "1.0" is
 * "1": the ONE form the file, the shadow, the env layer and /config all
 * read. `num` (when given) receives the value as a double, from ONE
 * division of two exact operands: with the integer part bounded by 2
 * and at most 9 fraction digits, every accepted digit string
 * accumulates below 3e9 (a `long long`, and exactly representable as a
 * double), so the division rounds once. Returns 1 when the spelling
 * parses and is in range. */
static int temperature_scan(const char *value, char *out, size_t cap,
                            double *num)
{
    if (!value || !*value)
        return 0;
    const char *p = value;
    const char *is = p;
    size_t ni = 0;
    while (*p >= '0' && *p <= '9') {
        p++;
        ni++;
    }
    if (ni == 0 || ni > 8)
        return 0; /* ".5" is not a spelling; a longer run is a typo */
    const char *fs = NULL;
    size_t nf = 0;
    if (*p == '.') {
        p++;
        fs = p;
        while (*p >= '0' && *p <= '9') {
            p++;
            nf++;
        }
        if (nf == 0 || nf > 9)
            return 0; /* "1.", and more precision than this knob carries */
    }
    if (*p != '\0')
        return 0; /* a sign, an exponent, a space: not this grammar */

    long long ip = 0;  /* the integer part's value */
    long long all = 0; /* every digit, integer then fraction */
    for (size_t i = 0; i < ni; i++) {
        ip = ip * 10 + (is[i] - '0');
        all = all * 10 + (is[i] - '0');
    }
    if (ip > 2)
        return 0;
    size_t last = 0; /* fraction digits up to the last significant one */
    for (size_t i = 0; i < nf; i++) {
        all = all * 10 + (fs[i] - '0');
        if (fs[i] != '0')
            last = i + 1;
    }
    if (ip == 2 && last != 0)
        return 0; /* 2.x is above the range */
    double scale = 1.0;
    for (size_t i = 0; i < nf; i++)
        scale *= 10.0;
    if (num)
        *num = (double)all / scale;
    if (out && cap) {
        char tmp[16];
        size_t n = 0;
        tmp[n++] = (char)('0' + ip); /* the bound leaves a single digit */
        if (last) {
            tmp[n++] = '.';
            for (size_t i = 0; i < last; i++)
                tmp[n++] = fs[i];
        }
        tmp[n] = '\0';
        snprintf(out, cap, "%s", tmp);
    }
    return 1;
}

int nm_config_valid_temperature(const char *value)
{
    return temperature_scan(value, NULL, 0, NULL);
}

int nm_config_temperature_canon(const char *value, char *out, size_t cap)
{
    return temperature_scan(value, out, cap, NULL);
}

/* ---------------------------------------------------------------- */
/* Scoped values (the provider's vocabulary)                         */
/* ---------------------------------------------------------------- */

/* One side of a `max_price` value: a positive decimal, canonicalized
 * (leading zeros gone, trailing fraction zeros gone). Its own scan, not
 * temperature_scan's: the range here is a price, not 0-2, and only the
 * grammar is shared. `0` (and `0.000`) is refused — a ceiling of zero
 * admits no endpoint at all, which is a request that can only fail. */
static int price_scan(const char *p, size_t n, char *out, size_t cap)
{
    size_t ni = 0, nf = 0, i = 0;
    while (i < n && p[i] >= '0' && p[i] <= '9') {
        i++;
        ni++;
    }
    if (ni == 0 || ni > 9)
        return 0; /* a bare '.5', or a longer run than a price needs */
    const char *fs = NULL;
    if (i < n && p[i] == '.') {
        i++;
        fs = p + i;
        while (i < n && p[i] >= '0' && p[i] <= '9') {
            i++;
            nf++;
        }
        if (nf == 0 || nf > 9)
            return 0; /* "3.", and more precision than $/Mtok carries */
    }
    if (i != n)
        return 0; /* a sign, an exponent, a space: not this grammar */

    int nonzero = 0;
    for (size_t k = 0; k < ni; k++)
        if (p[k] != '0')
            nonzero = 1;
    for (size_t k = 0; k < nf; k++)
        if (fs[k] != '0')
            nonzero = 1;
    if (!nonzero)
        return 0; /* a zero ceiling can never be served */

    size_t first = 0;
    while (first + 1 < ni && p[first] == '0')
        first++;
    size_t last = 0;
    for (size_t k = 0; k < nf; k++)
        if (fs[k] != '0')
            last = k + 1;

    char tmp[32];
    size_t o = 0;
    for (size_t k = first; k < ni; k++)
        tmp[o++] = p[k];
    if (last) {
        tmp[o++] = '.';
        for (size_t k = 0; k < last; k++)
            tmp[o++] = fs[k];
    }
    tmp[o] = '\0';
    if (out && cap)
        snprintf(out, cap, "%s", tmp);
    return 1;
}

int nm_config_max_price_canon(const char *raw, char *out, size_t cap)
{
    if (!raw || !*raw)
        return 0;
    const char *comma = strchr(raw, ',');
    if (!comma)
        return 0;
    if (strchr(comma + 1, ','))
        return 0; /* exactly two numbers, not three */
    char a[32], b[32];
    if (!price_scan(raw, (size_t)(comma - raw), a, sizeof(a)))
        return 0;
    if (!price_scan(comma + 1, strlen(comma + 1), b, sizeof(b)))
        return 0;
    if (out && cap)
        snprintf(out, cap, "%s,%s", a, b);
    return 1;
}

/* The scoped-value validator, installed by main.c (see conf.h). */
static NmConfigScopedValidator g_scoped_validator;

void nm_config_set_scoped_validator(NmConfigScopedValidator fn)
{
    g_scoped_validator = fn;
}

/* Validate + normalize ONE scoped key's value. `model` is any non-empty
 * id (a local daemon may serve private ids the catalog does not know)
 * and is this file's own shape; the three knob bases belong to the
 * PROVIDER, so the installed validator answers — the store cannot know
 * that `nitro` is a mode and `standard` is not. With no validator (a
 * pure unit test) the one shape this file owns (`max_price`) is checked
 * and everything else is accepted as typed. */
static int normalize_scoped_value(const NmConfig *c, const char *base,
                                  const char *provider, const char *raw,
                                  char *out, size_t cap)
{
    if (strcmp(base, NM_CFG_KEY_MODEL) == 0) {
        if (!raw || !*raw)
            return 0;
        snprintf(out, cap, "%s", raw);
        return 1;
    }
    if (g_scoped_validator)
        return g_scoped_validator(c, base, provider, raw, out, cap);
    if (strcmp(base, NM_CFG_KEY_MAX_PRICE) == 0)
        return nm_config_max_price_canon(raw, out, cap);
    if (!raw || !*raw)
        return 0;
    snprintf(out, cap, "%s", raw);
    return 1;
}

/* A bool spelling: 1/true/on/yes, 0/false/off/no (case-insensitive) —
 * the shape family_skip / searxng_enabled share. */
int nm_config_valid_bool(const char *value)
{
    if (!value || !*value)
        return 0;
    char v[8];
    size_t n = 0;
    for (; value[n] && n < sizeof(v) - 1; n++) {
        char ch = value[n];
        v[n] = (ch >= 'A' && ch <= 'Z') ? (char)(ch - 'A' + 'a') : ch;
    }
    v[n] = '\0';
    return strcmp(v, "1") == 0 || strcmp(v, "true") == 0 ||
           strcmp(v, "on") == 0 || strcmp(v, "yes") == 0 ||
           strcmp(v, "0") == 0 || strcmp(v, "false") == 0 ||
           strcmp(v, "off") == 0 || strcmp(v, "no") == 0;
}

/* The `off` spelling of a duration, case-insensitive. */
static int duration_off(const char *value)
{
    return value && (value[0] == 'o' || value[0] == 'O') &&
           (value[1] == 'f' || value[1] == 'F') &&
           (value[2] == 'f' || value[2] == 'F') && value[3] == '\0';
}

/* A positive decimal's ms value, or -1 when not one (or over INT_MAX).
 * Its own scan, not nm_config_valid_positive_int: that shape caps at
 * ~1e6 (a `rounds`-ish magnitude), while a stream-inactivity budget is
 * legitimately hours — the OLD env spelling accepted anything up to
 * INT_MAX, and this keeps that range. */
static long duration_parse(const char *value)
{
    long v = 0;
    if (!value || !*value)
        return -1;
    for (const char *p = value; *p; p++) {
        if (*p < '0' || *p > '9')
            return -1;
        int d = *p - '0';
        /* Guard BEFORE the multiply: `long` is 32-bit on Windows, so
         * a 20-digit value would overflow into UB and read as valid. */
        if (v > (2147483647L - d) / 10)
            return -1;
        v = v * 10 + d;
    }
    return v > 0 ? v : -1;
}

/* A duration: a positive decimal (ms, up to INT_MAX) or `off`
 * (case-insensitive) — the shape `timeout` / `run_command_timeout`
 * share. `off` is the ONE non-numeric spelling: a deadline is either a
 * budget or absent, and a negative budget (the old env spelling) is not
 * a thing. */
int nm_config_valid_duration(const char *value)
{
    return duration_off(value) || duration_parse(value) > 0;
}

int nm_config_duration_canon(const char *value, char *out, size_t cap)
{
    if (duration_off(value)) {
        snprintf(out, cap, "off");
        return 1;
    }
    if (duration_parse(value) > 0) {
        snprintf(out, cap, "%s", value); /* the decimal, verbatim */
        return 1;
    }
    return 0;
}

/* Normalize a validated truthy spelling to "on"/"off", so the shadow
 * file, /config's view and the env layer all read the same. The 'o'
 * prefix is ambiguous ("on" and "off" both start with it), so it is
 * disambiguated on the second character — the bug the old bool-valued
 * `reasoning` key sat on (renamed `reasoning_echo` when its value space
 * grew to three modes). */
static const char *normalize_bool(const char *value)
{
    if (value[0] == '1' || value[0] == 't' || value[0] == 'T' ||
        value[0] == 'y' || value[0] == 'Y')
        return "on";
    if (value[0] == 'o' || value[0] == 'O')
        return (value[1] == 'n' || value[1] == 'N') ? "on" : "off";
    return "off";
}

/* Case-insensitive compare of a token [s, s+n) against a literal. */
static int fam_token_eq(const char *s, size_t n, const char *lit)
{
    if (strlen(lit) != n)
        return 0;
    for (size_t i = 0; i < n; i++) {
        char a = s[i], b = lit[i];
        if (a >= 'A' && a <= 'Z')
            a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z')
            b = (char)(b - 'A' + 'a');
        if (a != b)
            return 0;
    }
    return 1;
}

/* Family set -> canonical spelling. Accepts `none`, `IPv4`, `IPv6`,
 * `IPv4+IPv6` (case-insensitive, optional spaces); canonical order is
 * IPv4 before IPv6. Returns 1 on success. The tokens ARE the
 * nm_family_name vocabulary (transport.h) — spelled here as literals
 * because this TU links nothing but itself; a drift test pins them. */
int nm_config_family_set_canon(const char *value, char *out, size_t cap)
{
    if (!value || !*value)
        return 0;
    int v4 = 0, v6 = 0, none = 0, ntokens = 0;
    const char *p = value;
    while (*p) {
        while (*p == ' ' || *p == '\t')
            p++;
        const char *s = p;
        while (*p && *p != '+' && *p != ' ' && *p != '\t')
            p++;
        size_t n = (size_t)(p - s);
        if (n == 0)
            return 0;
        if (fam_token_eq(s, n, "none"))
            none = 1;
        else if (fam_token_eq(s, n, "ipv4"))
            v4 = 1;
        else if (fam_token_eq(s, n, "ipv6"))
            v6 = 1;
        else
            return 0;
        ntokens++;
        while (*p == ' ' || *p == '\t')
            p++;
        if (*p == '+') {
            p++;
            if (!*p)
                return 0; /* trailing '+' with no token after it */
            continue;
        }
        if (*p)
            return 0; /* trailing junk */
    }
    if (none) {
        if (ntokens != 1 || v4 || v6)
            return 0;
        snprintf(out, cap, "none");
        return 1;
    }
    if (!v4 && !v6)
        return 0;
    if (v4 && v6)
        snprintf(out, cap, "IPv4+IPv6");
    else if (v4)
        snprintf(out, cap, "IPv4");
    else
        snprintf(out, cap, "IPv6");
    return 1;
}

int nm_config_valid_family_set(const char *value)
{
    char tmp[32];
    return nm_config_family_set_canon(value, tmp, sizeof(tmp));
}

/* ---------------------------------------------------------------- */
/* The `reasoning_echo` value space                                  */
/* ---------------------------------------------------------------- */

/* Case-insensitive membership of `value` in a NULL-terminated token
 * list (the vocabulary tables below are read off it). */
static int token_in(const char *value, const char *const *tokens)
{
    for (int i = 0; tokens[i]; i++)
        if (fam_token_eq(value, strlen(value), tokens[i]))
            return 1;
    return 0;
}

/* Four modes, with the old bool spellings folded in: `on` means `all`
 * (the pre-granularity behavior), so an existing config / env value
 * keeps meaning what it always meant. `turn` takes the vendors'
 * "interleaved" / "current_turn" words as aliases. */
static const char *const REASONING_OFF[] = { "off", "no", "false", "0",
                                             NULL };
static const char *const REASONING_TOOLS[] = { "tools", "tool", "calls",
                                               "tool-calls", "tool_calls",
                                               NULL };
static const char *const REASONING_ALL[] = { "all", "on", "true", "yes", "1",
                                             NULL };
static const char *const REASONING_TURN[] = { "turn", "current",
                                              "current-turn", "current_turn",
                                              "interleaved", NULL };

int nm_config_reasoning_echo_canon(const char *value, char *out, size_t cap)
{
    if (!value || !*value)
        return 0;
    const char *canon = token_in(value, REASONING_OFF)     ? "off"
                        : token_in(value, REASONING_TOOLS) ? "tools"
                        : token_in(value, REASONING_ALL)   ? "all"
                        : token_in(value, REASONING_TURN)  ? "turn"
                                                           : NULL;
    if (!canon)
        return 0;
    snprintf(out, cap, "%s", canon);
    return 1;
}

int nm_config_valid_reasoning_echo(const char *value)
{
    char tmp[16];
    return nm_config_reasoning_echo_canon(value, tmp, sizeof(tmp));
}

const char *nm_config_reasoning_echo_name(NmReasoningEcho mode)
{
    switch (mode) {
    case NM_REASONING_ECHO_TOOLS:
        return "tools";
    case NM_REASONING_ECHO_ALL:
        return "all";
    case NM_REASONING_ECHO_TURN:
        return "turn";
    case NM_REASONING_ECHO_OFF:
        break;
    }
    return "off";
}

NmReasoningEcho nm_config_reasoning_echo_mode(const NmConfig *c)
{
    const char *v =
        c ? nm_config_resolve(c, NM_CFG_KEY_REASONING_ECHO, NULL) : NULL;
    char canon[16];
    /* Nothing resolved (no store at all): the key's built-in default,
     * `all` — the same answer the store gives when no layer sets it. */
    if (!v || !nm_config_reasoning_echo_canon(v, canon, sizeof(canon)))
        return NM_REASONING_ECHO_ALL;
    return strcmp(canon, "tools") == 0  ? NM_REASONING_ECHO_TOOLS
           : strcmp(canon, "turn") == 0 ? NM_REASONING_ECHO_TURN
           : strcmp(canon, "all") == 0  ? NM_REASONING_ECHO_ALL
                                        : NM_REASONING_ECHO_OFF;
}

NmReasoningEcho nm_config_signature_echo_mode(const NmConfig *c)
{
    const char *v =
        c ? nm_config_resolve(c, NM_CFG_KEY_SIGNATURE_ECHO, NULL) : NULL;
    char canon[16];
    if (!v || !nm_config_reasoning_echo_canon(v, canon, sizeof(canon)))
        return NM_REASONING_ECHO_ALL;
    return strcmp(canon, "tools") == 0  ? NM_REASONING_ECHO_TOOLS
           : strcmp(canon, "turn") == 0 ? NM_REASONING_ECHO_TURN
           : strcmp(canon, "all") == 0  ? NM_REASONING_ECHO_ALL
                                        : NM_REASONING_ECHO_OFF;
}

/* ---------------------------------------------------------------- */
/* The `kbd` value space                                             */
/* ---------------------------------------------------------------- */

/* Three modes, with the bool spellings and the two terminal names a
 * user might reach for (`kitty` for the protocol, `legacy` for the
 * encodings it replaces). */
static const char *const KBD_AUTO[] = { "auto", "default", NULL };
static const char *const KBD_ON[] = { "on", "true", "yes", "1", "kitty",
                                      NULL };
static const char *const KBD_OFF[] = { "off", "no", "false", "0", "legacy",
                                       NULL };

int nm_config_kbd_canon(const char *value, char *out, size_t cap)
{
    if (!value || !*value)
        return 0;
    const char *canon = token_in(value, KBD_AUTO)  ? "auto"
                        : token_in(value, KBD_ON)  ? "on"
                        : token_in(value, KBD_OFF) ? "off"
                                                   : NULL;
    if (!canon)
        return 0;
    snprintf(out, cap, "%s", canon);
    return 1;
}

int nm_config_valid_kbd(const char *value)
{
    char tmp[16];
    return nm_config_kbd_canon(value, tmp, sizeof(tmp));
}

const char *nm_config_kbd_name(NmKbdMode mode)
{
    switch (mode) {
    case NM_KBD_ON:
        return "on";
    case NM_KBD_OFF:
        return "off";
    case NM_KBD_AUTO:
        break;
    }
    return "auto";
}

NmKbdMode nm_config_kbd_mode(const NmConfig *c)
{
    const char *v = c ? nm_config_resolve(c, NM_CFG_KEY_KBD, NULL) : NULL;
    char canon[16];
    if (!v || !nm_config_kbd_canon(v, canon, sizeof(canon)))
        return NM_KBD_AUTO;
    return strcmp(canon, "on") == 0    ? NM_KBD_ON
           : strcmp(canon, "off") == 0 ? NM_KBD_OFF
                                       : NM_KBD_AUTO;
}

/* ---------------------------------------------------------------- */
/* The `color` value space                                           */
/* ---------------------------------------------------------------- */

/* Three modes. `16` and `rgb` are the tier names; the spellings beside
 * them are the ones a terminal's own environment uses for the same
 * choice (`ansi`/`ansi16` are what a 16-color terminal calls itself,
 * `truecolor`/`24bit` are COLORTERM's two values), so a user who knows
 * COLORTERM can spell the override the same way. */
static const char *const COLOR_AUTO[] = { "auto", "default", NULL };
static const char *const COLOR_16[] = { "16", "ansi", "ansi16", "ansi-16",
                                        NULL };
static const char *const COLOR_RGB[] = { "rgb", "truecolor", "true-color",
                                         "24bit", "24-bit", "direct", NULL };

int nm_config_color_canon(const char *value, char *out, size_t cap)
{
    if (!value || !*value)
        return 0;
    const char *canon = token_in(value, COLOR_AUTO)  ? "auto"
                        : token_in(value, COLOR_16)  ? "16"
                        : token_in(value, COLOR_RGB) ? "rgb"
                                                     : NULL;
    if (!canon)
        return 0;
    snprintf(out, cap, "%s", canon);
    return 1;
}

int nm_config_valid_color(const char *value)
{
    char tmp[16];
    return nm_config_color_canon(value, tmp, sizeof(tmp));
}

const char *nm_config_color_name(NmColorMode mode)
{
    switch (mode) {
    case NM_COLOR_MODE_16:
        return "16";
    case NM_COLOR_MODE_RGB:
        return "rgb";
    case NM_COLOR_MODE_AUTO:
        break;
    }
    return "auto";
}

NmColorMode nm_config_color_mode(const NmConfig *c)
{
    const char *v = c ? nm_config_resolve(c, NM_CFG_KEY_COLOR, NULL) : NULL;
    char canon[16];
    if (!v || !nm_config_color_canon(v, canon, sizeof(canon)))
        return NM_COLOR_MODE_AUTO;
    return strcmp(canon, "16") == 0    ? NM_COLOR_MODE_16
           : strcmp(canon, "rgb") == 0 ? NM_COLOR_MODE_RGB
                                       : NM_COLOR_MODE_AUTO;
}

/* Validate + normalize ONE key's raw value into `out` (capped at
 * NM_CONFIG_VAL): 1 = accepted, 0 = rejected. The single place the
 * file layer, the environment layer and the shadow write-back all
 * agree about what a key accepts (before this, three if/else chains
 * had to be kept in step by hand). */
static int normalize_value(const char *key, const char *raw, char *out,
                           size_t cap)
{
    if (strcmp(key, NM_CFG_KEY_PROVIDER) == 0) {
        if (!nm_config_valid_provider(raw))
            return 0;
    } else if (strcmp(key, NM_CFG_KEY_ROUNDS) == 0 ||
               strcmp(key, NM_CFG_KEY_CONNECT_TIMEOUT) == 0 ||
               strcmp(key, NM_CFG_KEY_SEARXNG_TIMEOUT) == 0 ||
               strcmp(key, NM_CFG_KEY_WEB_FETCH_TIMEOUT) == 0 ||
               strcmp(key, NM_CFG_KEY_WEB_FETCH_MAX_OUTPUT) == 0 ||
               strcmp(key, NM_CFG_KEY_MAX_TOKENS) == 0) {
        if (!nm_config_valid_positive_int(raw))
            return 0;
    } else if (strcmp(key, NM_CFG_KEY_IMAGE_LIVE) == 0) {
        /* A positive decimal (the number of requests an image rides) or
         * `off` (every request carries the image). `0` is refused. */
        return nm_config_image_live_canon(raw, out, cap);
    } else if (strcmp(key, NM_CFG_KEY_TEMPERATURE) == 0) {
        /* A decimal in the published 0-2 range, canonicalized so every
         * layer reads one spelling (a token-count key is stored
         * verbatim; this one has a fraction to normalize). */
        return nm_config_temperature_canon(raw, out, cap);
    } else if (strcmp(key, NM_CFG_KEY_REASONING_ECHO) == 0 ||
               strcmp(key, NM_CFG_KEY_SIGNATURE_ECHO) == 0) {
        /* The keys whose value space is not a bool: off/tools/all (with
         * the old bool spellings folded in). Two keys, ONE canon — the
         * signature echo shares the trace echo's vocabulary. */
        return nm_config_reasoning_echo_canon(raw, out, cap);
    } else if (strcmp(key, NM_CFG_KEY_TERMINAL_CLIPBOARD) == 0) {
        /* auto / off, case-insensitive; everything else is refused. */
        if (fam_token_eq(raw, strlen(raw), "auto")) {
            snprintf(out, cap, "%s", "auto");
            return 1;
        }
        if (fam_token_eq(raw, strlen(raw), "off")) {
            snprintf(out, cap, "%s", "off");
            return 1;
        }
        return 0;
    } else if (strcmp(key, NM_CFG_KEY_KBD) == 0) {
        /* auto / on / off (bool spellings and kitty/legacy folded in). */
        return nm_config_kbd_canon(raw, out, cap);
    } else if (strcmp(key, NM_CFG_KEY_COLOR) == 0) {
        /* auto / 16 / rgb (ansi and truecolor folded in). */
        return nm_config_color_canon(raw, out, cap);
    } else if (strcmp(key, NM_CFG_KEY_TIMEOUT) == 0 ||
               strcmp(key, NM_CFG_KEY_RUN_COMMAND_TIMEOUT) == 0 ||
               strcmp(key, NM_CFG_KEY_TOOL_TIMEOUT) == 0 ||
               strcmp(key, NM_CFG_KEY_HANDSHAKE_TIMEOUT) == 0) {
        /* The duration keys: a positive decimal (ms) or `off`. Every
         * time-valued key in this table is milliseconds — the env
         * spellings say so with their _MS suffix, and a key that means
         * anything else is a bug. */
        return nm_config_duration_canon(raw, out, cap);
    } else if (strcmp(key, NM_CFG_KEY_CREDITS_TTL) == 0) {
        /* A duration in ms like the others, with a FLOOR: the TTL is a
         * balance-fetch cadence, and the app's failed-attempt backoff
         * is the window itself, so a sub-second value would hammer the
         * provider's balance endpoint three times a second. The floor
         * is also the unit migration's tripwire: this key used to be
         * documented in seconds, and a shadow or file line written
         * under that story (300, 60, ...) is refused HERE — loudly, at
         * load, with the invalid-value notice — instead of silently
         * becoming a 300 ms window. */
        if (!nm_config_duration_canon(raw, out, cap))
            return 0;
        return strcmp(out, "off") == 0 || duration_parse(out) >= 1000;
    } else if (strcmp(key, NM_CFG_KEY_POLL_TIMEOUT) == 0) {
        /* A duration shape too, but `off` is refused: a poll is bounded
         * by its ceiling or by the job's exit, never left unbounded
         * (which the clamp it feeds cannot express). */
        return nm_config_duration_canon(raw, out, cap) &&
               strcmp(out, "off") != 0;
    } else if (strcmp(key, NM_CFG_KEY_KEEPALIVE_IDLE) == 0) {
        /* A duration in ms like the others, but `off` is refused for
         * its own reason: "never idle out" is a staleness trap (the
         * pool would hold sockets a middlebox has already cut), and
         * `keepalive = off` is already the no-reuse spelling. */
        return nm_config_duration_canon(raw, out, cap) &&
               strcmp(out, "off") != 0;
    } else if (strcmp(key, NM_CFG_KEY_FAMILY_SKIP) == 0 ||
               strcmp(key, NM_CFG_KEY_SEARXNG_ENABLED) == 0 ||
               strcmp(key, NM_CFG_KEY_WEB_FETCH_ALLOW_PRIVATE) == 0 ||
               strcmp(key, NM_CFG_KEY_MENTIONS) == 0 ||
               strcmp(key, NM_CFG_KEY_SHELL_MODE) == 0 ||
               strcmp(key, NM_CFG_KEY_SERVED_NOTICE) == 0 ||
               strcmp(key, NM_CFG_KEY_SKILLS) == 0 ||
               strcmp(key, NM_CFG_KEY_KEEPALIVE) == 0 ||
               strcmp(key, NM_CFG_KEY_LOGIN_SHELL) == 0) {
        if (!nm_config_valid_bool(raw))
            return 0;
        snprintf(out, cap, "%s", normalize_bool(raw));
        return 1;
    } else if (strcmp(key, NM_CFG_KEY_SKIP_FAMILIES) == 0) {
        return nm_config_family_set_canon(raw, out, cap);
    }
    /* searxng: any non-empty URL (an endpoint). The model is not a key
     * of this table at all — it is `model.<provider>` (see
     * NM_CFG_KEY_MODEL). */
    snprintf(out, cap, "%s", raw);
    return 1;
}

const char *nm_config_key_at(size_t i)
{
    return i < NM_CFG_NKEYS ? KEYS[i].name : NULL;
}

const char *nm_config_env_name(const char *key)
{
    for (size_t i = 0; i < NM_CFG_NKEYS; i++)
        if (key && strcmp(key, KEYS[i].name) == 0)
            return KEYS[i].env;
    return NULL;
}

/* What the knob does, and which values it takes — the user-facing
 * words the /config card prints and the invalid-value refusal quotes.
 * Both are declared beside the key's name/env/default (KEYS[], the
 * ONE declaration) so no other surface can drift from them. NULL for
 * an unknown key; a NULL `vals` inside the table means "any non-empty
 * value" (normalize_value's fall-through). */
const char *nm_config_key_desc(const char *key)
{
    for (size_t i = 0; i < NM_CFG_NKEYS; i++)
        if (key && strcmp(key, KEYS[i].name) == 0)
            return KEYS[i].desc;
    return NULL;
}

const char *nm_config_key_values(const char *key)
{
    for (size_t i = 0; i < NM_CFG_NKEYS; i++)
        if (key && strcmp(key, KEYS[i].name) == 0)
            return KEYS[i].vals;
    return NULL;
}

const char *nm_config_default(const char *key)
{
    if (!key || !*key)
        return NULL;
    for (size_t i = 0; i < NM_CFG_NKEYS; i++)
        if (strcmp(key, KEYS[i].name) == 0)
            return KEYS[i].def;
    return NULL;
}

/* ---------------------------------------------------------------- */
/* Paths                                                             */
/* ---------------------------------------------------------------- */

/* $XDG_CONFIG_HOME wins, then HOME (USERPROFILE on Windows) + "/.config"
 * — context.c's chain, the same "~/.config" AGENTS.md discovery uses.
 * Empty when the home directory cannot be resolved. */
static void default_user_path(char *out, size_t cap)
{
    out[0] = '\0';
    if (g_user_override[0]) {
        snprintf(out, cap, "%s", g_user_override);
        return;
    }
    const char *env = getenv("NEVERMORE_CONFIG");
    if (env && *env) {
        snprintf(out, cap, "%s", env);
        return;
    }
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && *xdg) {
        snprintf(out, cap, "%s/nevermore/config", xdg);
        return;
    }
    const char *home = getenv("HOME");
#ifdef _WIN32
    if (!home || !*home)
        home = getenv("USERPROFILE");
#endif
    if (!home || !*home)
        return;
    snprintf(out, cap, "%s/.config/nevermore/config", home);
}

/* $XDG_STATE_HOME/nevermore/config or ~/.local/state/nevermore/config
 * — history.c's chain, so the shadow sits next to history/ and wire/.
 * %USERPROFILE%\AppData\Local\nevermore\config on Windows when no
 * XDG_STATE_HOME is set (no shlobj: the wire recorder's fallback
 * chain). */
static void default_shadow_path(char *out, size_t cap)
{
    out[0] = '\0';
    if (g_shadow_override[0]) {
        snprintf(out, cap, "%s", g_shadow_override);
        return;
    }
    const char *env = getenv("NEVERMORE_SHADOW_CONFIG");
    if (env && *env) {
        snprintf(out, cap, "%s", env);
        return;
    }
    /* $XDG_STATE_HOME is the documented state-dir knob on every
     * platform (history.c honors it too); a Windows session that sets
     * it is running under MSYS2, where "/" paths are what its tools
     * expect. Fall back to the native %LOCALAPPDATA% shape. */
    const char *xdg = getenv("XDG_STATE_HOME");
    if (xdg && *xdg) {
        snprintf(out, cap, "%s/nevermore/config", xdg);
        return;
    }
#ifdef _WIN32
    const char *home = getenv("USERPROFILE");
    if (!home || !*home)
        return;
    snprintf(out, cap, "%s\\AppData\\Local\\nevermore\\config", home);
#else
    const char *home = getenv("HOME");
    if (!home || !*home)
        return;
    snprintf(out, cap, "%s/.local/state/nevermore/config", home);
#endif
}

const char *nm_config_user_path(void)
{
    static char path[NM_CONFIG_PATH];
    default_user_path(path, sizeof(path));
    return path;
}

const char *nm_config_shadow_path(void)
{
    static char path[NM_CONFIG_PATH];
    default_shadow_path(path, sizeof(path));
    return path;
}

void nm_config_set_paths(const char *user_path, const char *shadow_path)
{
    snprintf(g_user_override, sizeof(g_user_override), "%s",
             user_path && *user_path ? user_path : "");
    snprintf(g_shadow_override, sizeof(g_shadow_override), "%s",
             shadow_path && *shadow_path ? shadow_path : "");
}

/* ---------------------------------------------------------------- */
/* Scanner (character-level)                                         */
/* ---------------------------------------------------------------- */

static int file_exists(const char *path)
{
    if (!path || !*path)
        return 0;
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    fclose(f);
    return 1;
}

/* Read a file into `buf` (cap bytes, NUL-terminated). Returns the byte
 * count, 0 when absent/unreadable/empty. */
static size_t read_file(const char *path, char *buf, size_t cap)
{
    if (!path || !*path)
        return 0;
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    size_t n = fread(buf, 1, cap, f);
    if (ferror(f))
        n = 0;
    fclose(f);
    buf[n] = '\0';
    return n;
}

static int is_space(char ch)
{
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' ||
           ch == '\f' || ch == '\v';
}

/* One config file into the given slot table. Character scan: skip
 * whitespace/comments, read `key`, expect `=`, take the rest of the
 * line trimmed as the value (verbatim — no quoting, no escapes).
 * Unknown keys, malformed lines and invalid values warn on stderr and
 * are skipped: a stale file must never brick startup. Returns the
 * number of keys accepted. */
static int scan_file(NmConfig *c, const char *path, const char *which,
                     int into_shadow)
{
    static char buf[NM_CONFIG_MAX + 1];
    size_t n = read_file(path, buf, NM_CONFIG_MAX);
    if (n == 0)
        return 0;

    int count = 0;
    const char *p = buf;
    while (*p) {
        while (*p && is_space(*p))
            p++;
        if (!*p)
            break;
        if (*p == '#') {
            while (*p && *p != '\n')
                p++;
            continue;
        }
        const char *key_start = p;
        while (*p && *p != '=' && *p != '\n')
            p++;
        const char *key_end = p;
        while (key_end > key_start && is_space(key_end[-1]))
            key_end--;
        if (*p != '=') {
            fprintf(stderr,
                    "nevermore: %s: malformed line (no '='): ignored\n",
                    which);
            while (*p && *p != '\n')
                p++;
            continue;
        }
        p++; /* past '=' */
        while (*p == ' ' || *p == '\t')
            p++;
        const char *val_start = p;
        while (*p && *p != '\n')
            p++;
        const char *val_end = p;
        while (val_end > val_start && is_space(val_end[-1]))
            val_end--;

        size_t klen = (size_t)(key_end - key_start);
        size_t vlen = (size_t)(val_end - val_start);
        if (klen == 0 || klen >= NM_CONFIG_LINE || vlen >= NM_CONFIG_VAL) {
            fprintf(stderr, "nevermore: %s: over-long line: ignored\n",
                    which);
            continue;
        }
        char key[NM_CONFIG_LINE];
        memcpy(key, key_start, klen);
        key[klen] = '\0';
        char val[NM_CONFIG_VAL];
        memcpy(val, val_start, vlen);
        val[vlen] = '\0';

        CfgKey *k = key_by_name(c, key);
        if (!k) {
            /* The plain model spelling is GONE: a model id belongs to
             * ONE provider, so the files carry `model.<provider>` only
             * (see conf.h). A stale line says why it is ignored. */
            if (strcmp(key, NM_CFG_KEY_MODEL) == 0) {
                fprintf(stderr,
                        "nevermore: %s: 'model' is provider-scoped: use "
                        "'model.<provider>': ignored\n",
                        which);
                continue;
            }
            /* A scoped key (`<base>.<provider>`) is a key in its own
             * right: the model memory, or one of the provider's three
             * pricing/routing knobs. */
            char base[NM_CFG_SCOPED_KEY], provider[NM_CFG_SCOPED_KEY];
            if (scoped_split(key, base, sizeof(base), provider,
                             sizeof(provider))) {
                char norm[NM_CONFIG_VAL];
                if (!normalize_scoped_value(c, base, provider, val, norm,
                                            sizeof(norm))) {
                    fprintf(stderr, "nevermore: %s: %s: invalid value "
                                    "'%s': ignored\n",
                            which, key, val);
                    continue;
                }
                CfgScoped *s = scoped_get_or_create(c, base, provider);
                if (!s) {
                    fprintf(stderr, "nevermore: %s: too many scoped keys "
                                    "(max %d): '%s' ignored\n",
                            which, NM_CFG_NSCOPED, key);
                    continue;
                }
                snprintf(into_shadow ? s->shadow : s->user, NM_CONFIG_VAL,
                         "%s", norm);
                count++;
                continue;
            }
            /* The scoped SHAPE with an unknown provider (or an unknown
             * base) is a more useful message than the generic
             * unknown-key line. */
            const char *dot = strchr(key, '.');
            if (dot && dot != key && dot[1]) {
                char b[NM_CFG_SCOPED_KEY];
                size_t blen = (size_t)(dot - key);
                if (blen < sizeof(b)) {
                    memcpy(b, key, blen);
                    b[blen] = '\0';
                    if (scoped_base_ok(b)) {
                        fprintf(stderr,
                                "nevermore: %s: unknown provider in key "
                                "'%s': ignored\n",
                                which, key);
                        continue;
                    }
                }
            }
            /* The key list is read off the one table, so it can never
             * drift out of the hint (it did: reasoning was missing).
             * The model is not a plain key, so it is advertised only in
             * the scoped half below. */
            fprintf(stderr, "nevermore: %s: unknown key '%s' (keys: ",
                    which, key);
            for (int i = 0; i < NM_CFG_NKEYS; i++)
                fprintf(stderr, "%s%s", i ? ", " : "", KEYS[i].name);
            fprintf(stderr, "; scoped: ");
            for (int i = 0; SCOPED_BASES[i]; i++)
                fprintf(stderr, "%s%s.<provider>", i ? ", " : "",
                        SCOPED_BASES[i]);
            fprintf(stderr, "): ignored\n");
            continue;
        }
        char norm[NM_CONFIG_VAL];
        if (!normalize_value(k->name, val, norm, sizeof(norm))) {
            fprintf(stderr, "nevermore: %s: %s: invalid value '%s': "
                            "ignored\n",
                    which, k->name, val);
            continue;
        }
        char *slot = into_shadow ? k->shadow : k->user;
        snprintf(slot, NM_CONFIG_VAL, "%s", norm);
        count++;
    }
    return count;
}

/* ---------------------------------------------------------------- */
/* Load / free                                                       */
/* ---------------------------------------------------------------- */

NmConfig *nm_config_new(void)
{
    NmConfig *c = calloc(1, sizeof(*c));
    if (!c)
        return NULL;
    init_keys(c);
    return c;
}

NmConfig *nm_config_load(void)
{
    NmConfig *c = nm_config_new();
    if (!c)
        return NULL;
    snprintf(c->user_path, sizeof(c->user_path), "%s", nm_config_user_path());
    snprintf(c->shadow_path, sizeof(c->shadow_path), "%s",
             nm_config_shadow_path());

    scan_file(c, c->user_path, "config", 0);
    c->shadow_count = scan_file(c, c->shadow_path, "shadow", 1);
    c->user_present = file_exists(c->user_path);
    return c;
}

void nm_config_free(NmConfig *c)
{
    if (!c)
        return;
    free(c->out);
    free(c);
}

/* ---------------------------------------------------------------- */
/* Resolution                                                        */
/* ---------------------------------------------------------------- */

/* The winning layer for a key, highest first. `*src` is the layer that
 * dictates; NM_CFG_DEFAULT when only the built-in default applies.
 * Returns the winning value (borrowed), or the key's built-in default
 * text when no layer sets it (may be NULL for model). A scoped key
 * resolves within its own slot; `model` is provider-aware (below). */
static const char *resolve_slot(const NmConfig *c, const char *key,
                                NmCfgSource *src)
{
    if (!c || !key) {
        if (src)
            *src = NM_CFG_DEFAULT;
        return NULL;
    }
    /* A scoped key (`model.<provider>`) has only the two persisted
     * layers, and resolves within its own slot. */
    if (scoped_split(key, NULL, 0, NULL, 0)) {
        CfgScoped *s = scoped_find_name(c, key);
        if (s) {
            if (s->shadow[0]) {
                if (src)
                    *src = NM_CFG_SHADOW;
                return s->shadow;
            }
            if (s->user[0]) {
                if (src)
                    *src = NM_CFG_USER;
                return s->user;
            }
        }
        if (src)
            *src = NM_CFG_DEFAULT;
        return NULL;
    }
    CfgKey *k = key_by_name((NmConfig *)c, key);
    if (!k) {
        if (src)
            *src = NM_CFG_DEFAULT;
        return NULL;
    }
    if (k->runtime[0]) {
        if (src)
            *src = NM_CFG_RUNTIME;
        return k->runtime;
    }
    if (k->cli[0]) {
        if (src)
            *src = NM_CFG_CLI;
        return k->cli;
    }
    if (k->env_v[0]) {
        if (src)
            *src = NM_CFG_ENV;
        return k->env_v;
    }
    if (k->shadow[0]) {
        if (src)
            *src = NM_CFG_SHADOW;
        return k->shadow;
    }
    if (k->user[0]) {
        if (src)
            *src = NM_CFG_USER;
        return k->user;
    }
    if (src)
        *src = NM_CFG_DEFAULT;
    return k->def;
}

/* The `model` key for an explicit provider — the ONE implementation
 * behind its resolution (resolve_slot delegates here with the store's
 * own provider). Highest layer first, the scoped spelling before the
 * plain one within each persisted layer. */
const char *nm_config_model_for(const NmConfig *c, const char *provider,
                                NmCfgSource *src)
{
    return nm_config_scoped_for(c, NM_CFG_KEY_MODEL, provider, src);
}

/* The generalized scoped resolution (see conf.h): `model` keeps the
 * layer chain a run-level decision needs; the three knob bases live in
 * the two persisted layers only. */
const char *nm_config_scoped_for(const NmConfig *c, const char *base,
                                 const char *provider, NmCfgSource *src)
{
    if (src)
        *src = NM_CFG_DEFAULT;
    if (!c || !scoped_base_ok(base))
        return NULL;

    CfgScoped *s = scoped_find_bs(c, base, provider);
    /* The run-level overrides (-m / $NEVERMORE_MODEL) are the top layers
     * of the ONE provider this run resolved — a model id is that
     * provider's, so another provider never inherits the pin. */
    if (strcmp(base, NM_CFG_KEY_MODEL) == 0 && provider &&
        c->model_scope[0] && strcmp(provider, c->model_scope) == 0) {
        if (c->model_cli[0]) {
            if (src)
                *src = NM_CFG_CLI;
            return c->model_cli;
        }
        if (c->model_env[0]) {
            if (src)
                *src = NM_CFG_ENV;
            return c->model_env;
        }
    }
    /* Every base, model included: the provider's own memory, shadow over
     * user. No plain spelling exists for any of them. */
    if (s && s->shadow[0]) {
        if (src)
            *src = NM_CFG_SHADOW;
        return s->shadow;
    }
    if (s && s->user[0]) {
        if (src)
            *src = NM_CFG_USER;
        return s->user;
    }
    return NULL;
}

NmCfgSource nm_config_source(const NmConfig *c, const char *key)
{
    NmCfgSource s = NM_CFG_DEFAULT;
    resolve_slot(c, key, &s);
    return s;
}

const char *nm_config_get(const NmConfig *c, const char *key)
{
    NmCfgSource s = NM_CFG_DEFAULT;
    const char *v = resolve_slot(c, key, &s);
    /* Explicit-layer semantics: NULL when only the default applies. */
    return s == NM_CFG_DEFAULT ? NULL : v;
}

const char *nm_config_resolve(const NmConfig *c, const char *key,
                              NmCfgSource *src)
{
    return resolve_slot(c, key, src);
}

/* Parse a validated positive decimal; `fallback` when unparseable. */
static int parse_int(const char *v, int fallback)
{
    if (!v || !*v || !nm_config_valid_rounds(v))
        return fallback;
    int n = 0;
    for (const char *p = v; *p; p++)
        n = n * 10 + (*p - '0');
    return n > 100000 ? 100000 : n;
}

int nm_config_resolve_int(const NmConfig *c, const char *key, int fallback)
{
    return parse_int(nm_config_resolve(c, key, NULL), fallback);
}

/* A duration key: >0 = ms, 0 = `off` (disabled), `fallback` when
 * unset. No 100000 clamp (parse_int's cap is for `rounds`-shaped keys;
 * a stream-inactivity budget is legitimately minutes to hours). */
int nm_config_resolve_duration_ms(const NmConfig *c, const char *key,
                                  int fallback)
{
    const char *v = nm_config_resolve(c, key, NULL);
    if (duration_off(v))
        return 0; /* `off`: no deadline */
    long n = duration_parse(v);
    return n > 0 ? (int)n : fallback;
}

/* The `temperature` key, resolved and parsed. Every layer validates on
 * write, so a value that fails to parse here means NO layer set the key
 * — and -1 is the request's own sentinel for "send no field". With no
 * store installed (a unit test with no config) the same -1 answers: the
 * provider's default rules. */
double nm_config_resolve_temperature(const NmConfig *c)
{
    double v = -1.0;
    if (!c)
        return v;
    if (!temperature_scan(nm_config_resolve(c, NM_CFG_KEY_TEMPERATURE, NULL),
                          NULL, 0, &v))
        return -1.0;
    return v;
}

/* The `image_live` key, resolved and parsed: the number of requests an
 * image rides, or 0 for `off` (every request carries the image). The
 * `off` → 0 mapping lives HERE, so no caller has to know the
 * spelling. Unset resolves to the key's built-in default (1). */
int nm_config_resolve_image_live(const NmConfig *c)
{
    const char *v = c ? nm_config_resolve(c, NM_CFG_KEY_IMAGE_LIVE, NULL)
                      : NULL;
    if (image_live_off(v))
        return 0; /* `off`: the image rides every request */
    int n = parse_int(v, 1);
    return n > 0 ? n : 1;
}

int nm_config_resolve_credits_ttl_ms(const NmConfig *c)
{
    /* 300000 ms is the five-minute window the key has always meant —
     * the decimal was redefined from seconds to ms (the one time-valued
     * key that was not), so the default keeps the behavior. */
    return nm_config_resolve_duration_ms(c, NM_CFG_KEY_CREDITS_TTL, 300000);
}

int nm_config_resolve_bool(const NmConfig *c, const char *key, int fallback)
{
    const char *v = nm_config_resolve(c, key, NULL);
    if (!v || !*v)
        return fallback;
    return strcmp(v, "on") == 0 || strcmp(v, "1") == 0 ||
           strcmp(v, "true") == 0 || strcmp(v, "yes") == 0;
}

int nm_config_get_bool(const NmConfig *c, const char *key, int fallback)
{
    const char *v = nm_config_get(c, key);
    if (!v || !*v)
        return fallback;
    return strcmp(v, "on") == 0 || strcmp(v, "1") == 0 ||
           strcmp(v, "true") == 0 || strcmp(v, "yes") == 0;
}

int nm_config_get_int(const NmConfig *c, const char *key, int fallback)
{
    return parse_int(nm_config_get(c, key), fallback);
}

const char *nm_config_source_name(NmCfgSource s)
{
    switch (s) {
    case NM_CFG_RUNTIME:
        return "runtime";
    case NM_CFG_CLI:
        return "command line";
    case NM_CFG_ENV:
        return "env";
    case NM_CFG_SHADOW:
        return "session shadow";
    case NM_CFG_USER:
        return "user config";
    default:
        return "built-in default";
    }
}

NmCfgView nm_config_view(const char *value, NmCfgSource src)
{
    NmCfgView v;
    if (value && *value) {
        v.value = value;
        v.layer = nm_config_source_name(src);
        return v;
    }
    /* No value and no default text to blame it on: the key is unset,
     * which is a state of its own. NM_CFG_DEFAULT would read as "a
     * built-in default applies", and for a key whose `def` is NULL
     * (`temperature`, `max_tokens`, an unset `model`) there is none. */
    v.value = NM_CFG_VALUE_UNSET;
    v.layer = NM_CFG_LAYER_UNSET;
    return v;
}

int nm_config_shadow_count(const NmConfig *c)
{
    return c ? c->shadow_count : 0;
}

int nm_config_user_present(const NmConfig *c)
{
    return c ? c->user_present : 0;
}

/* ---------------------------------------------------------------- */
/* Environment + CLI layers                                          */
/* ---------------------------------------------------------------- */

void nm_config_set_env(NmConfig *c)
{
    if (!c)
        return;
    for (int i = 0; i < NM_CFG_NKEYS; i++) {
        CfgKey *k = &c->keys[i];
        k->env_v[0] = '\0';
        const char *v = getenv(k->env);
        if (!v || !*v)
            continue;
        /* Validated + normalized exactly like the file layer: a typo
         * can never silently enable, disable or repoint anything. */
        char norm[NM_CONFIG_VAL];
        if (!normalize_value(k->name, v, norm, sizeof(norm)))
            continue;
        snprintf(k->env_v, NM_CONFIG_VAL, "%s", norm);
    }
}

void nm_config_set_cli(NmConfig *c, const char *key, const char *value)
{
    CfgKey *k = key_by_name(c, key);
    if (!k)
        return;
    snprintf(k->cli, NM_CONFIG_VAL, "%s", value && *value ? value : "");
}

void nm_config_bind_model(NmConfig *c, const char *cli_model)
{
    if (!c)
        return;
    c->model_cli[0] = '\0';
    c->model_env[0] = '\0';
    c->model_scope[0] = '\0';

    /* The provider is settled by now (file, environment, -p). Without
     * one there is nothing to bind the overrides to — and with none the
     * store cannot name a model at all. */
    const char *prov = resolve_slot(c, NM_CFG_KEY_PROVIDER, NULL);
    if (!prov || !*prov)
        return;
    snprintf(c->model_scope, sizeof(c->model_scope), "%s", prov);

    const char *env = getenv(NM_ENV_MODEL);
    if (env && *env)
        snprintf(c->model_env, sizeof(c->model_env), "%s", env);
    if (cli_model && *cli_model)
        snprintf(c->model_cli, sizeof(c->model_cli), "%s", cli_model);
}

/* ---------------------------------------------------------------- */
/* Shadow write-back                                                 */
/* ---------------------------------------------------------------- */

/* mkdir -p, character-level path walk (history.c's pattern). */
static int mkdir_p(const char *dir)
{
    char tmp[NM_CONFIG_PATH];
    snprintf(tmp, sizeof(tmp), "%s", dir);
    size_t len = strlen(tmp);
    if (len == 0)
        return -1;
    while (len > 1 && (tmp[len - 1] == '/' || tmp[len - 1] == '\\'))
        tmp[--len] = '\0';
    for (size_t i = 1; i <= len; i++) {
        if (tmp[i] == '/' || tmp[i] == '\\' || i == len) {
            char saved = tmp[i];
            tmp[i] = '\0';
#ifdef _WIN32
            DWORD attrs = GetFileAttributesA(tmp);
            if (attrs == INVALID_FILE_ATTRIBUTES) {
                if (!CreateDirectoryA(tmp, NULL) &&
                    GetLastError() != ERROR_ALREADY_EXISTS)
                    return -1;
            } else if (!(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
                return -1; /* a file is in the way: not our directory */
            }
#else
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
                return -1;
            /* EEXIST can also mean a FILE with that name. */
            struct stat st;
            if (stat(tmp, &st) != 0 || !S_ISDIR(st.st_mode))
                return -1;
#endif
            tmp[i] = saved;
        }
    }
    return 0;
}

/* Serialize the shadow layer into c->out (grown geometrically, reused
 * across writes: no per-change churn). Empty result = no keys. */
static void shadow_render(NmConfig *c)
{
    size_t need = 1;
    for (int i = 0; i < NM_CFG_NKEYS; i++)
        need += strlen(c->keys[i].name) + strlen(c->keys[i].shadow) + 8;
    for (int i = 0; i < c->n_scoped; i++)
        need += strlen(c->scoped[i].name) + strlen(c->scoped[i].shadow) + 8;
    if (need > c->out_cap) {
        size_t cap = c->out_cap ? c->out_cap : 256;
        while (cap < need)
            cap *= 2;
        char *p = realloc(c->out, cap);
        if (!p)
            return;
        c->out = p;
        c->out_cap = cap;
    }
    char *o = c->out;
    for (int i = 0; i < NM_CFG_NKEYS; i++) {
        if (!c->keys[i].shadow[0])
            continue;
        int n = snprintf(o, c->out_cap - (size_t)(o - c->out), "%s = %s\n",
                         c->keys[i].name, c->keys[i].shadow);
        if (n > 0)
            o += n;
    }
    for (int i = 0; i < c->n_scoped; i++) {
        if (!c->scoped[i].shadow[0])
            continue;
        int n = snprintf(o, c->out_cap - (size_t)(o - c->out), "%s = %s\n",
                         c->scoped[i].name, c->scoped[i].shadow);
        if (n > 0)
            o += n;
    }
    *o = '\0';
}

/* Write the shadow file (tmp + rename; removed when no key remains).
 * Returns 0 on success, -1 when there is no path or the write failed. */
static int shadow_flush(NmConfig *c)
{
    if (!c->shadow_path[0])
        return -1;
    shadow_render(c);
    if (!c->out || !c->out[0]) {
#ifdef _WIN32
        DeleteFileA(c->shadow_path);
#else
        remove(c->shadow_path);
#endif
        return 0;
    }
    char dir[NM_CONFIG_PATH];
    snprintf(dir, sizeof(dir), "%s", c->shadow_path);
    char *sep = strrchr(dir, '/');
    char *bslash = strrchr(dir, '\\');
    char *d = (sep && bslash) ? (sep > bslash ? sep : bslash)
                              : (sep ? sep : bslash);
    if (d) {
        *d = '\0';
        if (dir[0] && mkdir_p(dir) != 0)
            return -1;
    }

    char tmp[NM_CONFIG_PATH + 8];
    snprintf(tmp, sizeof(tmp), "%s.tmp", c->shadow_path);
    FILE *f = fopen(tmp, "wb");
    if (!f)
        return -1;
    size_t len = strlen(c->out);
    int ok = fwrite(c->out, 1, len, f) == len && fflush(f) == 0;
    if (fclose(f) != 0)
        ok = 0;
    if (!ok) {
        remove(tmp);
        return -1;
    }
#ifdef _WIN32
    if (!MoveFileExA(tmp, c->shadow_path, MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileA(tmp);
        return -1;
    }
#else
    if (rename(tmp, c->shadow_path) != 0) {
        remove(tmp);
        return -1;
    }
#endif
    return 0;
}

/* Does `value` pass THIS key's value space, canonical text into `out`?
 * 1 = the write may proceed, 0 = unknown key or a refused value. The
 * canonicalization is the one the file loader and the env layer use, so
 * a value cannot be legal in one layer and illegal in another. */
static int shadow_check(const NmConfig *c, const char *key, const char *value,
                        char *out, size_t cap)
{
    if (!key || !*key || !value || !*value)
        return 0;
    /* `model` has no persisted spelling: an id belongs to ONE provider,
     * so the files carry `model.<provider>` (the env/CLI layers are the
     * run-level overrides, never the shadow). */
    if (strcmp(key, NM_CFG_KEY_MODEL) == 0)
        return 0;
    char base[NM_CFG_SCOPED_KEY], provider[NM_CFG_SCOPED_KEY];
    if (scoped_split(key, base, sizeof(base), provider, sizeof(provider)))
        return normalize_scoped_value(c, base, provider, value, out, cap);
    CfgKey *k = key_by_name((NmConfig *)c, key);
    if (!k)
        return 0;
    return normalize_value(k->name, value, out, cap);
}

/* Store one CHECKED write in the shadow layer (no flush). */
static int shadow_store(NmConfig *c, const char *key, const char *norm)
{
    char base[NM_CFG_SCOPED_KEY], provider[NM_CFG_SCOPED_KEY];
    if (scoped_split(key, base, sizeof(base), provider, sizeof(provider))) {
        CfgScoped *s = scoped_get_or_create(c, base, provider);
        if (!s)
            return -1;
        if (!s->shadow[0])
            c->shadow_count++;
        snprintf(s->shadow, NM_CONFIG_VAL, "%s", norm);
        return 0;
    }
    CfgKey *k = key_by_name(c, key);
    if (!k)
        return -1;
    if (!k->shadow[0])
        c->shadow_count++;
    snprintf(k->shadow, NM_CONFIG_VAL, "%s", norm);
    return 0;
}

/* Drop one key's shadow line (no flush). `model`'s whole-memory
 * semantics belong to nm_config_shadow_reset, not here. */
static void shadow_remove_one(NmConfig *c, const char *key)
{
    char base[NM_CFG_SCOPED_KEY], provider[NM_CFG_SCOPED_KEY];
    if (scoped_split(key, base, sizeof(base), provider, sizeof(provider))) {
        CfgScoped *s = scoped_find_name(c, key);
        if (s && s->shadow[0]) {
            s->shadow[0] = '\0';
            c->shadow_count--;
        }
        return;
    }
    CfgKey *k = key_by_name(c, key);
    if (k && k->shadow[0]) {
        k->shadow[0] = '\0';
        c->shadow_count--;
    }
}

int nm_config_shadow_set(NmConfig *c, const char *key, const char *value)
{
    if (!c)
        return -1;
    if (!value || !*value)
        return nm_config_shadow_reset(c, key);
    char norm[NM_CONFIG_VAL];
    if (!shadow_check(c, key, value, norm, sizeof(norm)))
        return -1;
    if (shadow_store(c, key, norm) != 0)
        return -1;
    return shadow_flush(c);
}

int nm_config_shadow_set_many(NmConfig *c, const char *const *keys,
                              const char *const *values, size_t n)
{
    if (!c || !keys || !values || n == 0 || n > NM_CFG_WRITE_SET)
        return -1;
    /* Validate EVERY value before storing any: a preset is one user
     * intent, and a file that holds half of it is worse than one that
     * holds none. */
    char norm[NM_CFG_WRITE_SET][NM_CONFIG_VAL];
    for (size_t i = 0; i < n; i++) {
        if (!keys[i] || !*keys[i])
            return -1;
        if (!values[i] || !*values[i])
            continue; /* a removal needs no value check */
        if (!shadow_check(c, keys[i], values[i], norm[i], sizeof(norm[i])))
            return -1;
    }
    for (size_t i = 0; i < n; i++) {
        if (!values[i] || !*values[i]) {
            shadow_remove_one(c, keys[i]);
            continue;
        }
        if (shadow_store(c, keys[i], norm[i]) != 0)
            return -1;
    }
    return shadow_flush(c);
}

int nm_config_shadow_reset(NmConfig *c, const char *key)
{
    if (!c)
        return -1;
    if (!key) {
        for (int i = 0; i < NM_CFG_NKEYS; i++)
            c->keys[i].shadow[0] = '\0';
        for (int i = 0; i < c->n_scoped; i++)
            c->scoped[i].shadow[0] = '\0';
        c->shadow_count = 0;
        return shadow_flush(c);
    }
    /* A scoped key clears just its slot (idempotent: absent = done). */
    char base[NM_CFG_SCOPED_KEY], provider[NM_CFG_SCOPED_KEY];
    if (scoped_split(key, base, sizeof(base), provider, sizeof(provider))) {
        CfgScoped *s = scoped_find_name(c, key);
        if (s && s->shadow[0]) {
            s->shadow[0] = '\0';
            c->shadow_count--;
        }
        return shadow_flush(c);
    }
    CfgKey *k = key_by_name(c, key);
    if (!k)
        return -1;
    if (k->shadow[0])
        c->shadow_count--;
    k->shadow[0] = '\0';
    return shadow_flush(c);
}

/* ---------------------------------------------------------------- */
/* Runtime layer (never persisted)                                   */
/* ---------------------------------------------------------------- */

int nm_config_runtime_set(NmConfig *c, const char *key, const char *value)
{
    if (!c)
        return -1;
    CfgKey *k = key_by_name(c, key);
    if (!k)
        return -1;
    if (!value || !*value) {
        k->runtime[0] = '\0';
        return 0;
    }
    char norm[NM_CONFIG_VAL];
    if (!normalize_value(k->name, value, norm, sizeof(norm)))
        return -1;
    snprintf(k->runtime, NM_CONFIG_VAL, "%s", norm);
    return 0;
}

void nm_config_runtime_clear(NmConfig *c, const char *key)
{
    if (!c)
        return;
    if (!key) {
        for (int i = 0; i < NM_CFG_NKEYS; i++)
            c->keys[i].runtime[0] = '\0';
        return;
    }
    CfgKey *k = key_by_name(c, key);
    if (k)
        k->runtime[0] = '\0';
}

/* ---------------------------------------------------------------- */
/* Tool-worker snapshots                                            */
/* ---------------------------------------------------------------- */

char *nm_config_export_values(const NmConfig *c)
{
    NmJson *o = nm_json_new_object();
    if (!o)
        return NULL;
    if (c) {
        for (int i = 0; i < NM_CFG_NKEYS; i++) {
            const char *v = nm_config_resolve(c, c->keys[i].name, NULL);
            if (!v || !*v)
                continue;
            NmJson *s = nm_json_new_string(v);
            if (!s) {
                nm_json_free(o);
                return NULL;
            }
            nm_json_set(o, c->keys[i].name, s);
        }
    }
    char *out = nm_json_dump(o);
    nm_json_free(o);
    return out;
}

NmConfig *nm_config_import_values(const char *json)
{
    if (!json)
        return NULL;
    NmConfig *c = nm_config_new();
    if (!c)
        return NULL;
    const char *err = NULL;
    NmJson *o = nm_json_parse(json, strlen(json), &err);
    if (!o || nm_json_type(o) != NM_JSON_OBJECT) {
        nm_json_free(o);
        nm_config_free(c);
        return NULL;
    }
    size_t n = nm_json_len(o);
    for (size_t i = 0; i < n; i++) {
        const char *key = nm_json_key(o, i);
        const char *val = nm_json_str(nm_json_get(o, key));
        if (key && val)
            nm_config_set_cli(c, key, val);
    }
    nm_json_free(o);
    return c;
}

char *nm_config_runtime_export(const NmConfig *c)
{
    NmJson *o = nm_json_new_object();
    if (!o)
        return NULL;
    if (c) {
        for (int i = 0; i < NM_CFG_NKEYS; i++) {
            if (!c->keys[i].runtime[0])
                continue;
            NmJson *s = nm_json_new_string(c->keys[i].runtime);
            if (!s) {
                nm_json_free(o);
                return NULL;
            }
            nm_json_set(o, c->keys[i].name, s);
        }
    }
    char *out = nm_json_dump(o);
    nm_json_free(o);
    return out;
}

int nm_config_runtime_apply(NmConfig *c, const char *json)
{
    if (!c || !json)
        return -1;
    const char *err = NULL;
    NmJson *o = nm_json_parse(json, strlen(json), &err);
    if (!o || nm_json_type(o) != NM_JSON_OBJECT) {
        nm_json_free(o);
        return -1;
    }
    size_t n = nm_json_len(o);
    for (size_t i = 0; i < n; i++) {
        const char *key = nm_json_key(o, i);
        const char *val = nm_json_str(nm_json_get(o, key));
        if (key && val)
            nm_config_runtime_set(c, key, val);
    }
    nm_json_free(o);
    return 0;
}
