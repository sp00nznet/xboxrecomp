/*
 * The kernel's text exports: conversions, compares, numbers and printf.
 *
 * Every case is called through the thunk as a title calls it, with its text in
 * guest memory. A guard word follows each destination, because the easy way to
 * get these wrong is one terminator too many.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef void (*guest_fn)(void);
extern guest_fn recomp_lookup_kernel(uint32_t);
extern RECOMP_TLS uint32_t g_eax, g_esp;
extern ptrdiff_t g_xbox_mem_offset;

guest_fn recomp_lookup(uint32_t va);
guest_fn recomp_lookup(uint32_t va) { (void)va; return NULL; }
guest_fn recomp_lookup_manual(uint32_t va);
guest_fn recomp_lookup_manual(uint32_t va) { (void)va; return NULL; }

enum { THUNKS = 0x10000, STACK = 0x20000, SRC = 0x30000, DST = 0x40000, RESULT = 0x50000 };
enum { GUARD = 0xA5 };
#define TOO_SMALL ((uint32_t)STATUS_BUFFER_OVERFLOW)
#define INVALID   ((uint32_t)STATUS_INVALID_PARAMETER)

static uint8_t *memory;
static int failures;

#define G16(va) (*(uint16_t *)(memory + (va)))
#define G32(va) (*(uint32_t *)(memory + (va)))
#define CHARS(va) ((char *)memory + (va))

/* Exports 260 to 364 sit in the thunk table at their own distance from 260. */
static uint32_t call_n(unsigned ordinal, const uint32_t *args, size_t n)
{
    G32(STACK) = 0x12345678u;                       /* return address */
    memcpy(memory + STACK + 4, args, n * sizeof *args);
    g_esp = STACK;
    recomp_lookup_kernel(G32(THUNKS + 4 * (ordinal - 260)))();
    return g_eax;
}
#define CALL(ordinal, ...) \
    call_n(ordinal, (const uint32_t[]){ __VA_ARGS__ }, \
           sizeof((const uint32_t[]){ __VA_ARGS__ }) / sizeof(uint32_t))

#define CHECK(cond) \
    do { if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); failures++; } } while (0)

/* A counted string at va with its buffer right behind it, guard bytes after. */
static uint32_t ansi(uint32_t va, const char *text, unsigned max)
{
    memset(memory + va, GUARD, 1024);
    G16(va) = (uint16_t)strlen(text);
    G16(va + 2) = (uint16_t)max;
    G32(va + 4) = va + 8;
    memcpy(memory + va + 8, text, strlen(text));
    return va;
}

static uint32_t wide(uint32_t va, const char *text, unsigned max)
{
    unsigned i, n = (unsigned)strlen(text);

    ansi(va, "", max);
    G16(va) = (uint16_t)(n * 2);
    for (i = 0; i < n; i++)
        G16(va + 8 + i * 2) = (uint8_t)text[i];
    return va;
}

static uint32_t cstr(uint32_t va, const char *text) { strcpy(CHARS(va), text); return va; }

/* The buffer of the wide string at va holds text and, with nul, its end. */
static int is_wide(uint32_t va, const char *text, int nul)
{
    unsigned i, n = (unsigned)strlen(text);

    if (G16(va) != n * 2)
        return 0;
    for (i = 0; i < n; i++)
        if (G16(va + 8 + i * 2) != (uint8_t)text[i])
            return 0;
    return G16(va + 8 + n * 2) == (nul ? 0 : 0xA5A5);
}

static void test_conversions(void)
{
    /* 260 ANSI to Unicode, 308 back: empty, exact, too small */
    CHECK(CALL(260, wide(DST, "", 8), ansi(SRC, "abc", 3), 0) == 0 && is_wide(DST, "abc", 1));
    CHECK(CALL(260, wide(DST, "", 6), ansi(SRC, "abc", 3), 0) == TOO_SMALL);
    CHECK(CALL(260, wide(DST, "zz", 8), ansi(SRC, "", 0), 0) == 0 && G16(DST) == 0 && G16(DST + 8) == 0);
    CHECK(CALL(260, wide(DST, "", 8), ansi(SRC, "\xE9\x83", 2), 0) == 0 && is_wide(DST, "\xE9\x83", 1));

    CHECK(CALL(308, ansi(DST, "", 4), wide(SRC, "abc", 6), 0) == 0
          && G16(DST) == 3 && !strcmp(CHARS(DST + 8), "abc"));
    CHECK(CALL(308, ansi(DST, "", 4), wide(SRC, "abcdef", 12), 0) == TOO_SMALL
          && G16(DST) == 3 && !strcmp(CHARS(DST + 8), "abc"));
    CHECK(CALL(308, ansi(DST, "zz", 4), wide(SRC, "", 0), 0) == 0 && G16(DST) == 0 && CHARS(DST)[8] == 0);
    wide(SRC, "x", 2);
    G16(SRC + 8) = 0x20AC;
    CHECK(CALL(308, ansi(DST, "", 4), SRC, 0) == 0 && !strcmp(CHARS(DST + 8), "?"));

    /* 299/300 and 310/311/315: cut to fit, never an error */
    wide(DST, "", 0);
    CHECK(CALL(299, DST + 8, 6, RESULT, cstr(SRC, "hello"), 5) == 0 && G32(RESULT) == 6);
    CHECK(G16(DST + 8) == 'h' && G16(DST + 12) == 'l' && G16(DST + 14) == 0xA5A5);
    CHECK(CALL(299, DST + 8, 6, RESULT, SRC, 0) == 0 && G32(RESULT) == 0);
    CHECK(CALL(300, RESULT, SRC, 5) == 0 && G32(RESULT) == 10);
    CHECK(CALL(300, RESULT, SRC, 0) == 0 && G32(RESULT) == 0);

    memset(memory + DST, GUARD, 1024);
    wide(SRC, "hello", 10);
    CHECK(CALL(310, DST, 3, RESULT, SRC + 8, 10) == 0 && G32(RESULT) == 3 && !memcmp(CHARS(DST), "hel\xA5", 4));
    CHECK(CALL(315, DST, 9, RESULT, SRC + 8, 10) == 0 && G32(RESULT) == 5 && !memcmp(CHARS(DST), "HELLO\xA5", 6));
    CHECK(CALL(310, DST, 9, RESULT, SRC + 8, 0) == 0 && G32(RESULT) == 0);
    CHECK(CALL(311, RESULT, SRC + 8, 10) == 0 && G32(RESULT) == 5);
}

static void test_counted_strings(void)
{
    /* 314/276 into a buffer that just fits: no terminator behind it */
    CHECK(CALL(314, wide(DST, "", 4), wide(SRC, "aB", 4), 0) == 0 && is_wide(DST, "AB", 0));
    CHECK(CALL(276, wide(DST, "", 4), wide(SRC, "aB", 4), 0) == 0 && is_wide(DST, "ab", 0));
    CHECK(CALL(314, wide(DST, "", 6), wide(SRC, "aB", 4), 0) == 0 && is_wide(DST, "AB", 1));
    CHECK(CALL(314, wide(DST, "", 2), wide(SRC, "aB", 4), 0) == TOO_SMALL);

    /* 273 copy, 262/263 append: a terminator when there is room */
    CHECK(CALL(273, wide(DST, "zzzz", 8), wide(SRC, "ab", 4)) != INVALID && is_wide(DST, "ab", 1));
    CHECK(CALL(273, wide(DST, "", 4), wide(SRC, "abcd", 8)) != INVALID && is_wide(DST, "ab", 0));
    CHECK(CALL(262, wide(DST, "ab", 10), wide(SRC, "cd", 4)) == 0 && is_wide(DST, "abcd", 1));
    CHECK(CALL(262, wide(DST, "ab", 8), wide(SRC, "cd", 4)) == 0 && is_wide(DST, "abcd", 0));
    wide(SRC, "cd", 4);
    G16(SRC + 12) = 0;
    CHECK(CALL(263, wide(DST, "ab", 10), SRC + 8) == 0 && is_wide(DST, "abcd", 1));

    /* 261/262: an empty source may have no buffer */
    ansi(SRC, "", 0);
    G32(SRC + 4) = 0;
    CHECK(CALL(261, ansi(DST, "ab", 2), SRC) == 0 && G16(DST) == 2);
    CHECK(CALL(262, wide(DST, "ab", 4), SRC) == 0 && G16(DST) == 4);

    /* 270/271: that empty string is smaller than any other, and equal to itself */
    CHECK((int32_t)CALL(270, SRC, ansi(DST, "a", 1), 0) < 0);
    CHECK((int32_t)CALL(271, wide(DST, "a", 2), SRC, 0) > 0);
    CHECK(CALL(270, SRC, SRC, 0) == 0);
    /* '_' is behind the capitals and before the small letters */
    CHECK((int32_t)CALL(270, ansi(SRC, "a_b", 3), ansi(DST, "aab", 3), 0) < 0);
    CHECK((int32_t)CALL(270, SRC, DST, 1) > 0);
    CHECK((int32_t)CALL(271, wide(SRC, "a_b", 6), wide(DST, "aab", 6), 1) > 0);
}

static uint32_t parse(const char *text, uint32_t base)
{
    uint32_t narrow, status;

    CHECK(CALL(267, cstr(SRC, text), base, RESULT) == 0);
    narrow = G32(RESULT);
    status = CALL(309, wide(SRC, text, 64), base, RESULT);
    CHECK(status == 0 && G32(RESULT) == narrow);
    return narrow;
}

static void test_numbers(void)
{
    /* 292: base 0 is ten, zeros only on demand, a terminator only with room */
    memset(memory + DST, GUARD, 1024);
    CHECK(CALL(292, 255, 16, 8, DST) == 0 && !strcmp(CHARS(DST), "FF"));
    CHECK(CALL(292, 1234, 0, 4, DST) == 0 && !memcmp(CHARS(DST), "1234\xA5", 5));
    CHECK(CALL(292, 255, 16, (uint32_t)-6, DST + 16) == 0 && !memcmp(CHARS(DST + 16), "0000FF\xA5", 7));
    CHECK(CALL(292, 12345, 10, 4, DST) == TOO_SMALL);
    CHECK(CALL(292, 5, 7, 4, DST) == INVALID);

    /* 293: the value has no sign */
    CHECK(CALL(293, 0xFFFFFFFFu, 10, wide(DST, "", 40)) == 0 && is_wide(DST, "4294967295", 1));
    CHECK(CALL(293, 10, 0, wide(DST, "", 4)) == 0 && is_wide(DST, "10", 0));
    CHECK(CALL(293, 100, 10, wide(DST, "", 4)) == TOO_SMALL);

    /* 267/309: a leading zero is no prefix */
    CHECK(parse("010", 0) == 10);
    CHECK(parse("09", 0) == 9);
    CHECK(parse("0x1F", 0) == 31);
    CHECK(parse("0o17", 0) == 15);
    CHECK(parse("0b101", 0) == 5);
    CHECK(parse(" -345", 10) == (uint32_t)-345);
    CHECK(parse("789", 8) == 7);
}

static void test_printf(void)
{
    const double value = 1.5;
    uint32_t d[2], s = cstr(SRC, "text"), fmt = SRC + 0x1000, longest = SRC + 0x2000;

    memcpy(d, &value, sizeof d);
    memset(memory + DST, GUARD, 1024);

    /* a 64-bit argument starts at the next slot, whatever its address */
    CHECK(CALL(362, DST, cstr(fmt, "%I64d %d"), 5, 1, 7) == 12 && !strcmp(CHARS(DST), "4294967301 7"));
    CHECK(CALL(362, DST, cstr(fmt, "%d %I64d %d"), 3, 5, 1, 7) == 14 && !strcmp(CHARS(DST), "3 4294967301 7"));
    CHECK(CALL(362, DST, cstr(fmt, "%.2f %s"), d[0], d[1], s) == 9 && !strcmp(CHARS(DST), "1.50 text"));
    CHECK(CALL(362, DST, cstr(fmt, "%u %g"), 9, d[0], d[1]) == 5 && !strcmp(CHARS(DST), "9 1.5"));

    CHECK(CALL(362, DST, cstr(fmt, "%*.*d|%-5s|%%|%p"), 8, 5, 42, s, 0x12FF78) == 25
          && !strcmp(CHARS(DST), "   00042|text |%|0012FF78"));
    CHECK(CALL(362, DST, cstr(fmt, "a%cb"), 0) == 3 && !memcmp(CHARS(DST), "a\0b", 4));

    /* the destination as its own argument, which old code likes to do */
    CHECK(CALL(362, DST, cstr(fmt, "%s-%d"), s, 1) == 6);
    CHECK(CALL(362, DST, fmt, DST, 2) == 8 && !strcmp(CHARS(DST), "text-1-2"));

    /* no limit of its own on one conversion */
    memset(memory + longest, 'x', 700);
    CHARS(longest)[700] = 0;
    CHECK(CALL(362, DST, cstr(fmt, "%s!"), longest) == 701 && CHARS(DST)[700] == '!');

    /* 361, 363: -1 for a text that was cut, and nothing behind the buffer */
    memset(memory + DST, GUARD, 1024);
    CHECK(CALL(361, DST, 5, cstr(fmt, "%s"), s) == 4 && !strcmp(CHARS(DST), "text"));
    CHECK(CALL(361, DST, 4, fmt, s) == 0xFFFFFFFFu && !strcmp(CHARS(DST), "tex"));
    CHECK(CALL(361, DST, 4, cstr(fmt, "12345")) == 0xFFFFFFFFu && !strcmp(CHARS(DST), "123"));
    CHECK((uint8_t)CHARS(DST)[5] == GUARD);
    G32(RESULT) = 42;
    G32(RESULT + 4) = s;
    CHECK(CALL(363, DST, 64, cstr(fmt, "%d %s"), RESULT) == 7 && !strcmp(CHARS(DST), "42 text"));
    CHECK(CALL(364, DST, fmt, RESULT) == 7);
}

int main(void)
{
    unsigned i;

    memory = VirtualAlloc(NULL, 16 * 1024 * 1024, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!memory)
        return 10;
    g_xbox_mem_offset = (ptrdiff_t)memory;
    for (i = 260; i <= 364; i++)
        G32(THUNKS + 4 * (i - 260)) = 0x80000000u | i;
    xbox_kernel_set_thunk_address(THUNKS, 364 - 260 + 1);
    xbox_kernel_bridge_init();

    test_conversions();
    test_counted_strings();
    test_numbers();
    test_printf();

    if (!failures)
        puts("kernel text exports: ok");
    return failures != 0;
}
