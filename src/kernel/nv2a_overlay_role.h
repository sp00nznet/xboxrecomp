/*
 * nv2a_overlay_role.h - the overlay's grid unit and type roles
 * (overlay-menu-rework D2): the rules that turn a ui scale into the unit
 * u, each role's em and line box, and a line's baseline.
 *
 * Header only and pure (no libm, no font, no microui), so the font, the
 * menu and the layout ctest share the one copy of each rule. The face's
 * metrics come from the caller: the font module reads them from the
 * embedded faces, the ctest from the same TTF files.
 */
#ifndef NV2A_OVERLAY_ROLE_H
#define NV2A_OVERLAY_ROLE_H

/* The baked text sizes, one atlas slot each (nv2a_overlay_font.c). Roles
 * that share a face and an em band share a slot and are drawn from it
 * scaled: para from BODY. CAPTION has its own so a key cap's label is
 * baked at its own size, not shrunk from the small text. The two display
 * slots (D8, D10) hold the title's and the section headers' face: stock,
 * Atkinson Hyperlegible Bold. Three bits of a font handle name a slot. */
enum {
    OVL_FONT_SMALL,
    OVL_FONT_BODY,
    OVL_FONT_DISPLAY_TITLE,
    OVL_FONT_CAPTION,
    OVL_FONT_DISPLAY_HEADER,
    OVL_FONT_SLOTS
};

/* The text faces a slot is baked from. */
enum { OVL_TEXT_REGULAR, OVL_TEXT_BOLD, OVL_TEXT_FACES };
static const int nv2a_ovl_slot_face[OVL_FONT_SLOTS] = {
    [OVL_FONT_SMALL] = OVL_TEXT_REGULAR,
    [OVL_FONT_BODY] = OVL_TEXT_REGULAR,
    [OVL_FONT_DISPLAY_TITLE] = OVL_TEXT_BOLD,
    /* D2's table has the caption in Bold. Its key caps measured wider
     * and the Deck's keyboard footer kept one hint pair, under the two
     * D12 holds it to: Regular until the footer has the room. */
    [OVL_FONT_CAPTION] = OVL_TEXT_REGULAR,
    [OVL_FONT_DISPLAY_HEADER] = OVL_TEXT_BOLD,
};
/* Tracking in thousandths of the em, added after every glyph: the
 * section headers' upper case at +4% (D2), whose capitals set tight read
 * as one block. */
static const int nv2a_ovl_slot_track[OVL_FONT_SLOTS] = {
    [OVL_FONT_DISPLAY_HEADER] = 40,
};

enum nv2a_ovl_role {
    OVL_ROLE_TITLE,    /* the section name in the header */
    OVL_ROLE_HEADER,   /* section-header rows */
    OVL_ROLE_BODY,     /* row labels and values, rail labels, buttons */
    OVL_ROLE_PARA,     /* paragraph blocks (a mod's About, Author, State) */
    OVL_ROLE_SMALL,    /* the detail pane, breadcrumb, notes, hints, footer, dialog body */
    OVL_ROLE_CAPTION,  /* key-cap labels, counters */
    OVL_ROLES
};

/* A role at 1080 lines: its slot, its em in pixels, the smallest em it may
 * scale to (0: none) and its line box in units. */
struct nv2a_ovl_role_tok {
    int slot, em, floor, lh_u;
};

/* D2's table. The floors keep the small text and key caps readable at
 * 720p (s .667), where they still fit their line: small 11 em is a
 * 13.6 px box in a 15 px line. The header role takes the small floor too:
 * at 720p its 14 em would otherwise scale to 9 px. */
static const struct nv2a_ovl_role_tok nv2a_ovl_role_tok[OVL_ROLES] = {
    [OVL_ROLE_TITLE] = { OVL_FONT_DISPLAY_TITLE, 24, 0, 8 },
    [OVL_ROLE_HEADER] = { OVL_FONT_DISPLAY_HEADER, 14, 11, 5 },
    [OVL_ROLE_BODY] = { OVL_FONT_BODY, 18, 0, 6 },
    [OVL_ROLE_PARA] = { OVL_FONT_BODY, 18, 0, 7 },
    [OVL_ROLE_SMALL] = { OVL_FONT_SMALL, 14, 11, 5 },
    [OVL_ROLE_CAPTION] = { OVL_FONT_CAPTION, 12, 10, 4 },
};

/* The em the bake packs each slot at, at 1080 lines (the role that owns
 * it). */
static const int nv2a_ovl_slot_em[OVL_FONT_SLOTS] = {
    [OVL_FONT_SMALL] = 14, [OVL_FONT_BODY] = 18, [OVL_FONT_DISPLAY_TITLE] = 24,
    [OVL_FONT_CAPTION] = 12, [OVL_FONT_DISPLAY_HEADER] = 14,
};
static const int nv2a_ovl_slot_floor[OVL_FONT_SLOTS] = {
    [OVL_FONT_SMALL] = 11, [OVL_FONT_CAPTION] = 10, [OVL_FONT_DISPLAY_HEADER] = 11,
};

/* A positive value rounded to the nearest whole, as lroundf, without libm. */
static inline int nv2a_ovl_round(float f)
{
    return (int)(f < 0 ? f - 0.5f : f + 0.5f);
}

/* The grid unit (D2): every height, every offset from the panel's top and
 * every fixed width is a whole multiple of it, so the rhythm holds at any
 * scale where rounding each token alone let the ratios drift. */
static inline int nv2a_ovl_unit(float s)
{
    int u = nv2a_ovl_round(4.0f * s);
    return u < 1 ? 1 : u;
}

/* A slot's em at scale s, its floor applied. */
static inline int nv2a_ovl_slot_px(int slot, float s)
{
    int em, fl;
    if (slot < 0 || slot >= OVL_FONT_SLOTS)
        slot = OVL_FONT_BODY;
    em = nv2a_ovl_round(s * (float)nv2a_ovl_slot_em[slot]);
    fl = nv2a_ovl_slot_floor[slot];
    if (em < fl)
        em = fl;
    return em < 1 ? 1 : em;
}

/* A role's em at scale s, its floor applied. */
static inline int nv2a_ovl_role_em(int role, float s)
{
    const struct nv2a_ovl_role_tok *t = &nv2a_ovl_role_tok[role];
    int em = nv2a_ovl_round(s * (float)t->em);
    if (em < t->floor)
        em = t->floor;
    return em < 1 ? 1 : em;
}

/* The line box: the role's units, grown a unit at a time until it holds
 * the face's ascender-to-descender box (box px tall) at the role's em, so
 * a glyph never sticks out of its line. At 720p the caption's 10 em is a
 * 12.4 px box and its line grows from 4u = 12 to 5u = 15. */
static inline int nv2a_ovl_line_box(int lh_u, int u, float box)
{
    int n = (int)(box / (float)u);
    if ((float)(n * u) < box)
        n++;
    return u * (n > lh_u ? n : lh_u);
}

/* Where the baseline sits below a line's top: the face's box centred in
 * the line, then its ascent; asc and desc in pixels at the drawn em (desc
 * negative). Whole pixels keep every glyph's rows on the atlas's rows, so
 * every run on a row lands on the one pixel row. */
static inline int nv2a_ovl_baseline_off(int lh, float asc, float desc)
{
    return nv2a_ovl_round(((float)lh - (asc - desc)) * 0.5f + asc);
}

/* A glyph drawn in a line of lh at unit u: the line less a half unit
 * (at least a pixel) each side, so an icon or a pad glyph never stands
 * taller than the text beside it. */
static inline int nv2a_ovl_glyph_inset(int u)
{
    int i = u / 2;
    return i < 1 ? 1 : i;
}

#endif /* NV2A_OVERLAY_ROLE_H */
