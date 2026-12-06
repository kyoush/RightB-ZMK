/* Host tests of src/ptag_core.c: run `make -C tests`. No framework: a failed check prints its
 * line and the program exits with 1. */
#include <stdio.h>
#include <string.h>

#include <ptag_core.h>

static int failures;
static int checks;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(cond)) {                                                                             \
            failures++;                                                                            \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                 \
        }                                                                                          \
    } while (0)

#define KEY_A 0x04
#define KEY_Z 0x1D
#define KEY_1 0x1E
#define KEY_9 0x26
#define KEY_0 0x27
#define KEY_ENTER 0x28
#define KEY_BSPC 0x2A
#define KEY_SPACE 0x2C
#define KEY_MINUS 0x2D
#define KEY_DOT 0x37

static void test_hid_to_char(void) {
    CHECK(ptag_hid_to_char(KEY_A, false) == 0x61);
    CHECK(ptag_hid_to_char(KEY_A, true) == 0x41);
    CHECK(ptag_hid_to_char(KEY_Z, false) == 0x7A);
    CHECK(ptag_hid_to_char(KEY_1, false) == 0x31);
    CHECK(ptag_hid_to_char(KEY_9, false) == 0x39);
    CHECK(ptag_hid_to_char(KEY_0, false) == 0x30);
    CHECK(ptag_hid_to_char(KEY_SPACE, false) == 0x20);
    CHECK(ptag_hid_to_char(KEY_MINUS, false) == 0x2D);
    CHECK(ptag_hid_to_char(KEY_MINUS, true) == 0x5F);
    CHECK(ptag_hid_to_char(KEY_DOT, false) == 0x2E);
    CHECK(ptag_hid_to_char(KEY_ENTER, false) == 0); /* not a name character */
    CHECK(ptag_hid_to_char(0x03, false) == 0);
    CHECK(ptag_hid_to_char(0xE1, false) == 0);
}

static void test_name_edit(void) {
    char buf[PTAG_NAME_LEN + 1] = "";
    ptag_name_key(buf, KEY_A, false);
    ptag_name_key(buf, KEY_A + 1, true);
    ptag_name_key(buf, KEY_1, false);
    CHECK(strcmp(buf, "aB1") == 0);

    ptag_name_key(buf, KEY_BSPC, false);
    CHECK(strcmp(buf, "aB") == 0);
    ptag_name_key(buf, KEY_BSPC, false);
    ptag_name_key(buf, KEY_BSPC, false);
    ptag_name_key(buf, KEY_BSPC, false); /* backspace on an empty name */
    CHECK(strcmp(buf, "") == 0);

    ptag_name_key(buf, KEY_ENTER, false); /* ignored */
    ptag_name_key(buf, 0xE1, false);
    CHECK(strcmp(buf, "") == 0);

    /* The length stops at PTAG_NAME_LEN and the terminator stays. */
    char full[PTAG_NAME_LEN + 2];
    memset(full, 0x7E, sizeof(full));
    full[0] = 0;
    for (int i = 0; i < 30; i++) {
        ptag_name_key(full, KEY_A, false);
    }
    CHECK(strlen(full) == PTAG_NAME_LEN);
    CHECK(full[PTAG_NAME_LEN] == 0);
    CHECK(full[PTAG_NAME_LEN + 1] == 0x7E); /* nothing written past the end */
    ptag_name_key(full, KEY_BSPC, false);
    CHECK(strlen(full) == PTAG_NAME_LEN - 1);
}

static void test_name_trim(void) {
    char a[PTAG_NAME_LEN + 1] = "Desk  ";
    ptag_name_trim(a);
    CHECK(strcmp(a, "Desk") == 0);
    char b[PTAG_NAME_LEN + 1] = "   ";
    ptag_name_trim(b);
    CHECK(strcmp(b, "") == 0);
    char c[PTAG_NAME_LEN + 1] = "a b";
    ptag_name_trim(c);
    CHECK(strcmp(c, "a b") == 0);
    char d[PTAG_NAME_LEN + 1] = "";
    ptag_name_trim(d);
    CHECK(strcmp(d, "") == 0);
}

static void test_adjust(void) {
    CHECK(ptag_adj_max(PTAG_ADJ_HUE) == 359);
    CHECK(ptag_adj_max(PTAG_ADJ_SAT) == 100);
    CHECK(ptag_adj_max(PTAG_ADJ_BRT) == 100);
    CHECK(ptag_adj_max(PTAG_ADJ_OLED) == 255);
    CHECK(ptag_adj_max(PTAG_ADJ_POWER) == 100);

    CHECK(ptag_oled_step(100, 1, false) == 101);
    CHECK(ptag_oled_step(100, -1, false) == 99);
    CHECK(ptag_oled_step(100, 1, true) == 116);
    CHECK(ptag_oled_step(100, -1, true) == 84);
    CHECK(ptag_oled_step(0, -1, false) == 0);
    CHECK(ptag_oled_step(5, -1, true) == 0);
    CHECK(ptag_oled_step(255, 1, false) == 255);
    CHECK(ptag_oled_step(250, 1, true) == 255);

    /* Turning all the way both ways never leaves 0-255. */
    int v = 0x70;
    for (int i = 0; i < 100; i++) {
        v = ptag_oled_step(v, 1, true);
        CHECK(v >= 0 && v <= 255);
    }
    CHECK(v == 255);
    for (int i = 0; i < 100; i++) {
        v = ptag_oled_step(v, -1, true);
        CHECK(v >= 0 && v <= 255);
    }
    CHECK(v == 0);
}

static void test_record_layout(void) {
    /* The size is stored in flash: changing it breaks existing keyboards. */
    CHECK(sizeof(struct ptag_cfg) == 2 + PTAG_MAX_PROFILES * (PTAG_NAME_LEN + 1));
    CHECK(sizeof(struct ptag_cfg) == 106);
    CHECK(offsetof(struct ptag_cfg, oled) == 1);
    CHECK(offsetof(struct ptag_cfg, names) == 2);
}

static void test_cfg_roundtrip(void) {
    struct ptag_settings a, b;
    ptag_settings_defaults(&a);
    CHECK(a.oled == PTAG_OLED_DEFAULT);
    CHECK(a.names[0][0] == 0);

    a.oled = 200;
    strcpy(a.names[0], "Desk");
    strcpy(a.names[7], "123456789012");
    struct ptag_cfg rec;
    ptag_cfg_encode(&a, &rec);
    CHECK(rec.version == PTAG_CFG_VERSION);

    ptag_settings_defaults(&b);
    CHECK(ptag_cfg_decode(&rec, sizeof(rec), &b) == PTAG_CFG_OK);
    CHECK(b.oled == 200);
    CHECK(strcmp(b.names[0], "Desk") == 0);
    CHECK(strcmp(b.names[7], "123456789012") == 0);
    CHECK(b.names[3][0] == 0);
}

static void test_cfg_rejects(void) {
    struct ptag_settings src, s;
    struct ptag_cfg rec;
    ptag_settings_defaults(&src);
    src.oled = 10;
    strcpy(src.names[1], "keep");
    ptag_cfg_encode(&src, &rec);

    /* Unknown version: defaults stay. */
    struct ptag_cfg bad = rec;
    bad.version = PTAG_CFG_VERSION + 1;
    ptag_settings_defaults(&s);
    CHECK(ptag_cfg_decode(&bad, sizeof(bad), &s) == PTAG_CFG_BAD_VERSION);
    CHECK(s.oled == PTAG_OLED_DEFAULT && s.names[1][0] == 0);
    bad.version = 0;
    CHECK(ptag_cfg_decode(&bad, sizeof(bad), &s) == PTAG_CFG_BAD_VERSION);

    /* Wrong size (truncated, or a longer record from a newer firmware). */
    CHECK(ptag_cfg_decode(&rec, sizeof(rec) - 1, &s) == PTAG_CFG_BAD_SIZE);
    CHECK(ptag_cfg_decode(&rec, 0, &s) == PTAG_CFG_BAD_SIZE);
    uint8_t longer[sizeof(rec) + 4];
    memset(longer, 0, sizeof(longer));
    memcpy(longer, &rec, sizeof(rec));
    CHECK(ptag_cfg_decode(longer, sizeof(longer), &s) == PTAG_CFG_BAD_SIZE);
    CHECK(s.oled == PTAG_OLED_DEFAULT && s.names[1][0] == 0);
}

static void test_cfg_unterminated_name(void) {
    /* A damaged record must not give a name without a terminator. */
    struct ptag_cfg rec;
    memset(&rec, 0x41, sizeof(rec));
    rec.version = PTAG_CFG_VERSION;
    struct ptag_settings s;
    ptag_settings_defaults(&s);
    CHECK(ptag_cfg_decode(&rec, sizeof(rec), &s) == PTAG_CFG_OK);
    for (int i = 0; i < PTAG_MAX_PROFILES; i++) {
        CHECK(s.names[i][PTAG_NAME_LEN] == 0);
        CHECK(strlen(s.names[i]) == PTAG_NAME_LEN);
    }
}

static void test_legacy_keys(void) {
    CHECK(ptag_legacy_name_index("0") == 0);
    CHECK(ptag_legacy_name_index("7") == 7);
    CHECK(ptag_legacy_name_index("8") == -1);
    CHECK(ptag_legacy_name_index("10") == -1);
    CHECK(ptag_legacy_name_index("") == -1);
    CHECK(ptag_legacy_name_index("a") == -1);
    CHECK(ptag_legacy_name_index("oled") == -1);
    CHECK(ptag_legacy_name_index("cfg") == -1);
}

static void test_legacy_migration(void) {
    struct ptag_legacy l;
    memset(&l, 0, sizeof(l));
    CHECK(!l.seen);

    ptag_legacy_set_name(&l, 2, "Laptop", 7);
    CHECK(l.seen);
    ptag_legacy_set_name(&l, 5, "twelve chars!!!", 15); /* longer than allowed */
    ptag_legacy_set_name(&l, 8, "x", 2);                /* out of range: ignored */
    ptag_legacy_set_name(&l, -1, "x", 2);
    l.oled = 33;
    l.oled_seen = true;

    struct ptag_settings s;
    ptag_settings_defaults(&s);
    strcpy(s.names[0], "untouched");
    ptag_legacy_apply(&l, &s);
    CHECK(strcmp(s.names[2], "Laptop") == 0);
    CHECK(strlen(s.names[5]) == PTAG_NAME_LEN);
    CHECK(s.names[5][PTAG_NAME_LEN] == 0);
    CHECK(strcmp(s.names[0], "untouched") == 0); /* names not seen stay */
    CHECK(s.names[1][0] == 0);
    CHECK(s.oled == 33);

    /* Without an old "oled" key the value stays. */
    struct ptag_legacy only_bri;
    memset(&only_bri, 0, sizeof(only_bri));
    only_bri.seen = true; /* "bri" */
    ptag_settings_defaults(&s);
    ptag_legacy_apply(&only_bri, &s);
    CHECK(s.oled == PTAG_OLED_DEFAULT);

    /* An old name shorter than its record is cut at the NUL. */
    struct ptag_legacy m;
    memset(&m, 0, sizeof(m));
    ptag_legacy_set_name(&m, 0, "ab\0cd", 5);
    CHECK(strcmp(m.names[0], "ab") == 0);

    /* An old name that was set again replaces the earlier one. */
    ptag_legacy_set_name(&l, 2, "X", 2);
    ptag_settings_defaults(&s);
    ptag_legacy_apply(&l, &s);
    CHECK(strcmp(s.names[2], "X") == 0);
}

static void test_typing_sequence(void) {
    /* A whole name as typed on the keyboard: Shift+D, e, s, k, space, 2, backspace, 3. */
    char buf[PTAG_NAME_LEN + 1] = "";
    ptag_name_key(buf, KEY_A + 3, true);
    ptag_name_key(buf, KEY_A + 4, false);
    ptag_name_key(buf, KEY_A + 18, false);
    ptag_name_key(buf, KEY_A + 10, false);
    ptag_name_key(buf, KEY_SPACE, false);
    ptag_name_key(buf, KEY_1 + 1, false);
    ptag_name_key(buf, KEY_BSPC, false);
    ptag_name_key(buf, KEY_1 + 2, false);
    ptag_name_trim(buf);
    CHECK(strcmp(buf, "Desk 3") == 0);
}

int main(void) {
    test_hid_to_char();
    test_name_edit();
    test_name_trim();
    test_adjust();
    test_record_layout();
    test_cfg_roundtrip();
    test_cfg_rejects();
    test_cfg_unterminated_name();
    test_legacy_keys();
    test_legacy_migration();
    test_typing_sequence();
    printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
