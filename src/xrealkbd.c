/*
 * xrealkbd — USB HID Keyboard injector for XREAL One Pro (/dev/hidg1, Report ID 7).
 *
 * Works alongside xrealmouse (Report ID 1) and hid_report_service (Report ID 2)
 * on the composite /dev/hidg1 gadget interface.
 *
 * Usage:
 *   xrealkbd [options] [text ...]
 *   echo "Привет мир" | xrealkbd --layout=ru-mac
 *
 * Options:
 *   --layout=en|ru-mac|ru-pc   Keyboard layout mapping (default: ru-mac)
 *   --delay=MS                 Key press/release delay in ms (default: 12)
 *   --enter                    Press Enter after typing text
 *   --key=NAME                 Send special key / combo (enter, tab, esc, bs,
 *                              space, left, right, up, down, cmd+v, ctrl+v,
 *                              cmd+space, ctrl+space, alt+shift, ...)
 *   --test                     Check if /dev/hidg1 has Keyboard Report ID 7 active
 */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define HID_PATH       "/dev/hidg1"
#define HID_DESC_PATH  "/sys/kernel/config/usb_gadget/g0/functions/hid.usb1/report_desc"
#define KBD_REPORT_ID  0x07

/* HID modifier bitmask */
#define MOD_LCTRL   0x01
#define MOD_LSHIFT  0x02
#define MOD_LALT    0x04
#define MOD_LGUI    0x08
#define MOD_RCTRL   0x10
#define MOD_RSHIFT  0x20
#define MOD_RALT    0x40
#define MOD_RGUI    0x80

/* Common HID keycodes (Usage Page 0x07) */
#define KEY_A       0x04
#define KEY_B       0x05
#define KEY_C       0x06
#define KEY_D       0x07
#define KEY_E       0x08
#define KEY_F       0x09
#define KEY_G       0x0A
#define KEY_H       0x0B
#define KEY_I       0x0C
#define KEY_J       0x0D
#define KEY_K       0x0E
#define KEY_L       0x0F
#define KEY_M       0x10
#define KEY_N       0x11
#define KEY_O       0x12
#define KEY_P       0x13
#define KEY_Q       0x14
#define KEY_R       0x15
#define KEY_S       0x16
#define KEY_T       0x17
#define KEY_U       0x18
#define KEY_V       0x19
#define KEY_W       0x1A
#define KEY_X       0x1B
#define KEY_Y       0x1C
#define KEY_Z       0x1D

#define KEY_1       0x1E
#define KEY_2       0x1F
#define KEY_3       0x20
#define KEY_4       0x21
#define KEY_5       0x22
#define KEY_6       0x23
#define KEY_7       0x24
#define KEY_8       0x25
#define KEY_9       0x26
#define KEY_0       0x27

#define KEY_ENTER   0x28
#define KEY_ESC     0x29
#define KEY_BS      0x2A
#define KEY_TAB     0x2B
#define KEY_SPACE   0x2C
#define KEY_MINUS   0x2D
#define KEY_EQUAL   0x2E
#define KEY_LBRACE  0x2F
#define KEY_RBRACE  0x30
#define KEY_BSLASH  0x31
#define KEY_SEMI    0x33
#define KEY_APOS    0x34
#define KEY_GRAVE   0x35
#define KEY_COMMA   0x36
#define KEY_DOT     0x37
#define KEY_SLASH   0x38
#define KEY_DEL     0x4C
#define KEY_RIGHT   0x4F
#define KEY_LEFT    0x50
#define KEY_DOWN    0x51
#define KEY_UP      0x52

enum layout_mode {
    LAYOUT_EN = 0,
    LAYOUT_RU_MAC = 1,
    LAYOUT_RU_PC = 2
};

struct key_stroke {
    uint8_t mod;
    uint8_t code;
};

static int g_delay_ms = 12;

static int send_kbd_report(int fd, uint8_t mod, uint8_t code) {
    uint8_t r[9];
    memset(r, 0, sizeof(r));
    r[0] = KBD_REPORT_ID;
    r[1] = mod;
    r[2] = 0x00;
    r[3] = code;
    ssize_t n = write(fd, r, sizeof(r));
    return (n == (ssize_t)sizeof(r)) ? 0 : -1;
}

static int tap_key(int fd, uint8_t mod, uint8_t code) {
    if (send_kbd_report(fd, mod, code) < 0) return -1;
    usleep((useconds_t)g_delay_ms * 1000u);
    if (send_kbd_report(fd, 0, 0) < 0) return -1;
    usleep((useconds_t)g_delay_ms * 1000u);
    return 0;
}

/* Map Unicode codepoint -> (mod, HID keycode) */
static int map_codepoint(uint32_t cp, enum layout_mode layout, struct key_stroke *out) {
    out->mod = 0;
    out->code = 0;

    /* Common control & whitespace */
    if (cp == ' ')  { out->code = KEY_SPACE; return 1; }
    if (cp == '\n') { out->code = KEY_ENTER; return 1; }
    if (cp == '\t') { out->code = KEY_TAB;   return 1; }
    if (cp == '\r') { return 0; }

    /* Digits 0-9 are identical across EN, RU-Mac, RU-PC */
    if (cp >= '1' && cp <= '9') { out->code = (uint8_t)(KEY_1 + (cp - '1')); return 1; }
    if (cp == '0') { out->code = KEY_0; return 1; }

    /* ASCII letters (always US QWERTY scan codes) */
    if (cp >= 'a' && cp <= 'z') { out->code = (uint8_t)(KEY_A + (cp - 'a')); return 1; }
    if (cp >= 'A' && cp <= 'Z') { out->mod = MOD_LSHIFT; out->code = (uint8_t)(KEY_A + (cp - 'A')); return 1; }

    /* Cyrillic ЙЦУКЕН (U+0410..U+044F + Ё U+0401 / ё U+0451) */
    if ((cp >= 0x0410 && cp <= 0x044F) || cp == 0x0401 || cp == 0x0451) {
        int upper = 0;
        uint32_t lc = cp;
        if (cp == 0x0401) { upper = 1; lc = 0x0451; }
        else if (cp >= 0x0410 && cp <= 0x042F) { upper = 1; lc = cp + 0x20; }

        if (lc == 0x0451) { /* ё */
            out->code = (layout == LAYOUT_RU_MAC) ? KEY_BSLASH : KEY_GRAVE;
            out->mod = upper ? MOD_LSHIFT : 0;
            return 1;
        }
        /* Table indexed by (lc - 0x0430) for а..я */
        static const uint8_t cyr_map[32] = {
            /* а */ KEY_F,      /* б */ KEY_COMMA,  /* в */ KEY_D,      /* г */ KEY_U,
            /* д */ KEY_L,      /* е */ KEY_T,      /* ж */ KEY_SEMI,   /* з */ KEY_P,
            /* и */ KEY_B,      /* й */ KEY_Q,      /* к */ KEY_R,      /* л */ KEY_K,
            /* м */ KEY_V,      /* н */ KEY_Y,      /* о */ KEY_J,      /* п */ KEY_G,
            /* р */ KEY_H,      /* с */ KEY_C,      /* т */ KEY_N,      /* у */ KEY_E,
            /* ф */ KEY_A,      /* х */ KEY_LBRACE, /* ц */ KEY_W,      /* ч */ KEY_X,
            /* ш */ KEY_I,      /* щ */ KEY_O,      /* ъ */ KEY_RBRACE, /* ы */ KEY_S,
            /* ь */ KEY_M,      /* э */ KEY_APOS,   /* ю */ KEY_DOT,    /* я */ KEY_Z
        };
        if (lc >= 0x0430 && lc <= 0x044F) {
            out->code = cyr_map[lc - 0x0430];
            out->mod = upper ? MOD_LSHIFT : 0;
            return 1;
        }
    }

    /* Typography normalization (common in Whisper output) */
    if (cp == 0x2013 || cp == 0x2014) cp = '-';      /* – — -> - */
    if (cp == 0x00AB || cp == 0x00BB || cp == 0x201C || cp == 0x201D) cp = '"';
    if (cp == 0x2018 || cp == 0x2019) cp = '\'';
    if (cp == 0x2026) cp = '.';                      /* … -> . */

    /* Punctuation by layout */
    if (layout == LAYOUT_RU_MAC) {
        switch (cp) {
            case '-': out->code = KEY_MINUS; return 1;
            case '_': out->mod = MOD_LSHIFT; out->code = KEY_MINUS; return 1;
            case '=': out->code = KEY_EQUAL; return 1;
            case '+': out->mod = MOD_LSHIFT; out->code = KEY_EQUAL; return 1;
            case '!': out->mod = MOD_LSHIFT; out->code = KEY_1; return 1;
            case '"': out->mod = MOD_LSHIFT; out->code = KEY_2; return 1;
            case 0x2116: out->mod = MOD_LSHIFT; out->code = KEY_3; return 1; /* № */
            case '%': out->mod = MOD_LSHIFT; out->code = KEY_4; return 1;
            case ':': out->mod = MOD_LSHIFT; out->code = KEY_5; return 1;
            case ',': out->mod = MOD_LSHIFT; out->code = KEY_6; return 1;
            case '.': out->mod = MOD_LSHIFT; out->code = KEY_7; return 1;
            case ';': out->mod = MOD_LSHIFT; out->code = KEY_8; return 1;
            case '(': out->mod = MOD_LSHIFT; out->code = KEY_9; return 1;
            case ')': out->mod = MOD_LSHIFT; out->code = KEY_0; return 1;
            case '/': out->code = KEY_SLASH; return 1;
            case '?': out->mod = MOD_LSHIFT; out->code = KEY_SLASH; return 1;
            default: break;
        }
    } else if (layout == LAYOUT_RU_PC) {
        switch (cp) {
            case '-': out->code = KEY_MINUS; return 1;
            case '_': out->mod = MOD_LSHIFT; out->code = KEY_MINUS; return 1;
            case '=': out->code = KEY_EQUAL; return 1;
            case '+': out->mod = MOD_LSHIFT; out->code = KEY_EQUAL; return 1;
            case '!': out->mod = MOD_LSHIFT; out->code = KEY_1; return 1;
            case '"': out->mod = MOD_LSHIFT; out->code = KEY_2; return 1;
            case 0x2116: out->mod = MOD_LSHIFT; out->code = KEY_3; return 1; /* № */
            case ';': out->mod = MOD_LSHIFT; out->code = KEY_4; return 1;
            case '%': out->mod = MOD_LSHIFT; out->code = KEY_5; return 1;
            case ':': out->mod = MOD_LSHIFT; out->code = KEY_6; return 1;
            case '?': out->mod = MOD_LSHIFT; out->code = KEY_7; return 1;
            case '*': out->mod = MOD_LSHIFT; out->code = KEY_8; return 1;
            case '(': out->mod = MOD_LSHIFT; out->code = KEY_9; return 1;
            case ')': out->mod = MOD_LSHIFT; out->code = KEY_0; return 1;
            case '.': out->code = KEY_SLASH; return 1;
            case ',': out->mod = MOD_LSHIFT; out->code = KEY_SLASH; return 1;
            case '/': out->mod = MOD_LSHIFT; out->code = KEY_BSLASH; return 1;
            case '\\': out->code = KEY_BSLASH; return 1;
            default: break;
        }
    } else {
        /* US English ASCII punctuation */
        switch (cp) {
            case '!': out->mod = MOD_LSHIFT; out->code = KEY_1; return 1;
            case '@': out->mod = MOD_LSHIFT; out->code = KEY_2; return 1;
            case '#': out->mod = MOD_LSHIFT; out->code = KEY_3; return 1;
            case '$': out->mod = MOD_LSHIFT; out->code = KEY_4; return 1;
            case '%': out->mod = MOD_LSHIFT; out->code = KEY_5; return 1;
            case '^': out->mod = MOD_LSHIFT; out->code = KEY_6; return 1;
            case '&': out->mod = MOD_LSHIFT; out->code = KEY_7; return 1;
            case '*': out->mod = MOD_LSHIFT; out->code = KEY_8; return 1;
            case '(': out->mod = MOD_LSHIFT; out->code = KEY_9; return 1;
            case ')': out->mod = MOD_LSHIFT; out->code = KEY_0; return 1;
            case '-': out->code = KEY_MINUS; return 1;
            case '_': out->mod = MOD_LSHIFT; out->code = KEY_MINUS; return 1;
            case '=': out->code = KEY_EQUAL; return 1;
            case '+': out->mod = MOD_LSHIFT; out->code = KEY_EQUAL; return 1;
            case '[': out->code = KEY_LBRACE; return 1;
            case '{': out->mod = MOD_LSHIFT; out->code = KEY_LBRACE; return 1;
            case ']': out->code = KEY_RBRACE; return 1;
            case '}': out->mod = MOD_LSHIFT; out->code = KEY_RBRACE; return 1;
            case '\\': out->code = KEY_BSLASH; return 1;
            case '|': out->mod = MOD_LSHIFT; out->code = KEY_BSLASH; return 1;
            case ';': out->code = KEY_SEMI; return 1;
            case ':': out->mod = MOD_LSHIFT; out->code = KEY_SEMI; return 1;
            case '\'': out->code = KEY_APOS; return 1;
            case '"': out->mod = MOD_LSHIFT; out->code = KEY_APOS; return 1;
            case '`': out->code = KEY_GRAVE; return 1;
            case '~': out->mod = MOD_LSHIFT; out->code = KEY_GRAVE; return 1;
            case ',': out->code = KEY_COMMA; return 1;
            case '<': out->mod = MOD_LSHIFT; out->code = KEY_COMMA; return 1;
            case '.': out->code = KEY_DOT; return 1;
            case '>': out->mod = MOD_LSHIFT; out->code = KEY_DOT; return 1;
            case '/': out->code = KEY_SLASH; return 1;
            case '?': out->mod = MOD_LSHIFT; out->code = KEY_SLASH; return 1;
            default: break;
        }
    }
    return 0;
}

static uint32_t next_utf8(const unsigned char **p) {
    const unsigned char *s = *p;
    if (!*s) return 0;
    if (s[0] < 0x80) { *p = s + 1; return s[0]; }
    if ((s[0] & 0xE0) == 0xC0 && s[1]) {
        uint32_t cp = ((uint32_t)(s[0] & 0x1F) << 6) | (uint32_t)(s[1] & 0x3F);
        *p = s + 2;
        return cp;
    }
    if ((s[0] & 0xF0) == 0xE0 && s[1] && s[2]) {
        uint32_t cp = ((uint32_t)(s[0] & 0x0F) << 12) |
                      ((uint32_t)(s[1] & 0x3F) << 6) |
                      (uint32_t)(s[2] & 0x3F);
        *p = s + 3;
        return cp;
    }
    if ((s[0] & 0xF8) == 0xF0 && s[1] && s[2] && s[3]) {
        uint32_t cp = ((uint32_t)(s[0] & 0x07) << 18) |
                      ((uint32_t)(s[1] & 0x3F) << 12) |
                      ((uint32_t)(s[2] & 0x3F) << 6) |
                      (uint32_t)(s[3] & 0x3F);
        *p = s + 4;
        return cp;
    }
    *p = s + 1;
    return 0;
}

static int parse_key_combo(const char *spec, struct key_stroke *out) {
    out->mod = 0;
    out->code = 0;
    char buf[128];
    snprintf(buf, sizeof(buf), "%s", spec);
    for (char *c = buf; *c; c++) *c = (char)tolower((unsigned char)*c);

    char *tok = strtok(buf, "+");
    while (tok) {
        if (!strcmp(tok, "ctrl") || !strcmp(tok, "lctrl")) out->mod |= MOD_LCTRL;
        else if (!strcmp(tok, "shift") || !strcmp(tok, "lshift")) out->mod |= MOD_LSHIFT;
        else if (!strcmp(tok, "alt") || !strcmp(tok, "opt") || !strcmp(tok, "lalt")) out->mod |= MOD_LALT;
        else if (!strcmp(tok, "cmd") || !strcmp(tok, "gui") || !strcmp(tok, "win") || !strcmp(tok, "meta")) out->mod |= MOD_LGUI;
        else if (!strcmp(tok, "enter") || !strcmp(tok, "return")) out->code = KEY_ENTER;
        else if (!strcmp(tok, "esc") || !strcmp(tok, "escape")) out->code = KEY_ESC;
        else if (!strcmp(tok, "bs") || !strcmp(tok, "backspace")) out->code = KEY_BS;
        else if (!strcmp(tok, "del") || !strcmp(tok, "delete")) out->code = KEY_DEL;
        else if (!strcmp(tok, "tab")) out->code = KEY_TAB;
        else if (!strcmp(tok, "space")) out->code = KEY_SPACE;
        else if (!strcmp(tok, "left")) out->code = KEY_LEFT;
        else if (!strcmp(tok, "right")) out->code = KEY_RIGHT;
        else if (!strcmp(tok, "up")) out->code = KEY_UP;
        else if (!strcmp(tok, "down")) out->code = KEY_DOWN;
        else if (strlen(tok) == 1 && tok[0] >= 'a' && tok[0] <= 'z') out->code = (uint8_t)(KEY_A + (tok[0] - 'a'));
        else if (strlen(tok) == 1 && tok[0] >= '1' && tok[0] <= '9') out->code = (uint8_t)(KEY_1 + (tok[0] - '1'));
        else if (strlen(tok) == 1 && tok[0] == '0') out->code = KEY_0;
        else return -1;
        tok = strtok(NULL, "+");
    }
    return (out->mod || out->code) ? 0 : -1;
}

static int check_descriptor(void) {
    int fd = open(HID_DESC_PATH, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "xrealkbd: cannot read %s: %s\n", HID_DESC_PATH, strerror(errno));
        return 1;
    }
    uint8_t buf[512];
    ssize_t n = read(fd, buf, sizeof(buf));
    close(fd);
    if (n <= 0) {
        fprintf(stderr, "xrealkbd: empty report_desc\n");
        return 1;
    }
    int has_mouse = 0, has_kbd = 0;
    for (ssize_t i = 0; i + 5 < n; i++) {
        if (buf[i] == 0x05 && buf[i + 1] == 0x01 && buf[i + 2] == 0x09 && buf[i + 3] == 0x02)
            has_mouse = 1;
        if (buf[i] == 0x05 && buf[i + 1] == 0x01 && buf[i + 2] == 0x09 && buf[i + 3] == 0x06)
            has_kbd = 1;
    }
    printf("hid.usb1 report_desc (%zd bytes): mouse=%d keyboard=%d hidg1=%s\n",
           n, has_mouse, has_kbd, access(HID_PATH, W_OK) == 0 ? "writable" : "unavailable");
    return has_kbd ? 0 : 2;
}

static int type_utf8(int fd, const char *text, enum layout_mode layout) {
    const unsigned char *p = (const unsigned char *)text;
    while (*p) {
        uint32_t cp = next_utf8(&p);
        if (!cp) continue;
        struct key_stroke ks;
        if (map_codepoint(cp, layout, &ks)) {
            if (tap_key(fd, ks.mod, ks.code) < 0) return -1;
        }
    }
    return 0;
}

int main(int argc, char **argv) {
    enum layout_mode layout = LAYOUT_RU_MAC;
    int do_enter = 0;
    int do_test = 0;
    const char *key_spec = NULL;
    int first_text = -1;

    for (int i = 1; i < argc; i++) {
        if (!strncmp(argv[i], "--layout=", 9)) {
            const char *v = argv[i] + 9;
            if (!strcmp(v, "en")) layout = LAYOUT_EN;
            else if (!strcmp(v, "ru-mac")) layout = LAYOUT_RU_MAC;
            else if (!strcmp(v, "ru-pc")) layout = LAYOUT_RU_PC;
            else { fprintf(stderr, "xrealkbd: unknown layout '%s'\n", v); return 1; }
        } else if (!strncmp(argv[i], "--delay=", 8)) {
            g_delay_ms = atoi(argv[i] + 8);
            if (g_delay_ms < 2) g_delay_ms = 2;
            if (g_delay_ms > 200) g_delay_ms = 200;
        } else if (!strcmp(argv[i], "--enter")) {
            do_enter = 1;
        } else if (!strcmp(argv[i], "--test")) {
            do_test = 1;
        } else if (!strncmp(argv[i], "--key=", 6)) {
            key_spec = argv[i] + 6;
        } else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            printf("Usage: xrealkbd [--layout=en|ru-mac|ru-pc] [--delay=MS] [--enter] [--key=COMBO] [--test] [text|-]\n");
            return 0;
        } else {
            first_text = i;
            break;
        }
    }

    if (do_test) return check_descriptor();

    int fd = open(HID_PATH, O_WRONLY | O_NONBLOCK);
    if (fd < 0) {
        fprintf(stderr, "xrealkbd: open %s failed: %s\n", HID_PATH, strerror(errno));
        return 1;
    }

    if (key_spec) {
        struct key_stroke ks;
        if (parse_key_combo(key_spec, &ks) < 0) {
            fprintf(stderr, "xrealkbd: invalid key '%s'\n", key_spec);
            close(fd);
            return 1;
        }
        int rc = tap_key(fd, ks.mod, ks.code);
        close(fd);
        return rc < 0 ? 1 : 0;
    }

    if (first_text < 0 || !strcmp(argv[first_text], "-")) {
        char buf[4096];
        while (fgets(buf, sizeof(buf), stdin)) {
            if (type_utf8(fd, buf, layout) < 0) {
                fprintf(stderr, "xrealkbd: write failed: %s\n", strerror(errno));
                close(fd);
                return 1;
            }
        }
    } else {
        for (int i = first_text; i < argc; i++) {
            if (i > first_text && tap_key(fd, 0, KEY_SPACE) < 0) {
                close(fd);
                return 1;
            }
            if (type_utf8(fd, argv[i], layout) < 0) {
                fprintf(stderr, "xrealkbd: write failed: %s\n", strerror(errno));
                close(fd);
                return 1;
            }
        }
    }

    if (do_enter) tap_key(fd, 0, KEY_ENTER);
    close(fd);
    return 0;
}
