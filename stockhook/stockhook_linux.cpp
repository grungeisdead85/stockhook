// stockhook_linux.cpp
// =====================================================================
// STOCKHOOK for the native Linux build of Dwarf Fortress 53.17.
// The tables, matching and colour logic are stockhook_dll.cpp's (layout 6),
// unchanged; see that file for how they work. Only finding and patching the
// two functions differs. No addresses are built in: at every launch both are
// found by byte pattern and the assumptions the hook rests on are checked,
// so a DF update that only moves things needs no rebuild. If any check
// fails, DF is left alone and stockhook.log says which. Tested on 53.17.
// BUILD:
//   g++ -std=c++17 -O2 -fPIC -shared -static-libstdc++ -static-libgcc
//       -o dfhooks_stockhook.so stockhook_linux.cpp
// =====================================================================
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdarg>
#include <cstddef>
#include <cerrno>
#include <elf.h>
#include <link.h>
#include <unistd.h>
#include <sys/mman.h>

static const size_t JMP_LEN = 14;
// vtable byte offsets of the item's getType, getSubtype, getMaterial and
// getMaterialIndex (checked against item_toolst in this build).
static const size_t VT_GET_TYPE = 0x00, VT_GET_SUBTYPE = 0x08,
                    VT_GET_MAT_TYPE = 0x10, VT_GET_MAT_INDEX = 0x18;

// =====================================================================
// THE BLOCK: the shared tables, laid out byte for byte
// =====================================================================
// stockhook.lua writes these at the SAME offsets (its OFF table). Change
// one side, change the other, and raise LAYOUT so a mismatch refuses
// rather than misreads.
static const uint32_t LAYOUT = 6;   // 2: EF_PART, CF_EXACT_INDEX; 3: material aliases; 4: larger tables; 5: colour rows (2026-11-02); 6: automatic target, list count (2026-11-09)

// Layout 4 (2026-11-02): room for generated rows (every tool kind as a type,
// every tree as a material in each list with a Wood entry): 4096 entries,
// 4096 module bits per pile, 32768 claims. About 2.8 MB, static.
static const int MAX_CLAIMS  = 32768;
static const int MAX_ENTRIES = 4096;
static const int MAX_PILES   = 2048;
static const int PILE_BYTES  = 512;   // 4096 module entry bits per pile
static const int ALIAS_SLOTS = 4096;  // material alias hash table (power of 2)
static const int MAX_COLOUR  = 8192;  // colour rows (layout 5)
static const int N_LISTS     = 128;   // stockpile_list values covered

#pragma pack(push, 1)

// A claim: items matching it are this DLL's to answer, by one entry.
// -1 in subtype, mat_type or mat_index means "any", except that a claim
// with CF_EXACT_INDEX matches mat_index -1 only: DF's refined coal is
// builtin COAL with mat_index -1, beside coke (0) and charcoal (1), and has
// to be claimable on its own (layout 2).
enum : int32_t { CF_EXACT_INDEX = 0x01 };
struct Claim {
    int16_t  item_type;    // 0
    int16_t  subtype;      // 2
    int16_t  mat_type;     // 4
    uint16_t entry;        // 6   index into entries[]
    int32_t  mat_index;    // 8
    int32_t  flags;        // 12  CF_*
};                         // 16 bytes

// An entry: how a pile's settings decide for the items claimed under it.
enum : uint8_t { KIND_NONE = 0, KIND_FOLLOW = 1, KIND_MODULE = 2, KIND_NEVER = 3 };
// FOLLOW: a byte of DF's own settings decides (e.g. bars_other_mats[Coal]).
// MODULE: a bit RM keeps per pile decides (a mod's own row).
// NEVER:  no pile takes it (keys that must never be hauled).
enum : uint8_t { EF_ALSO_VANILLA = 0x01, EF_PART = 0x02, EF_VANILLA_ITEM = 0x04 };
// ALSO_VANILLA: when the entry says no, DF's own answer is asked as well.
// PART: a MODULE entry that is a part of a vanilla entry (Coke and Charcoal
//   of Coal). In a pile Lua listed, its bit decides, with no group needed.
//   Anywhere else (a hauling route stop's settings), the vanilla entry's
//   byte decides, as it would without Stockhook: vec_offset / vec_index
//   name that byte and group_mask that entry's group.
// VANILLA_ITEM (with PART): the part covers items DF itself files under the
//   vanilla entry (oak beds under Beds, coke under Coal, a tool kind under
//   Tools). Its row decides only whether the pile wants that part; the
//   rest of the pile's settings (materials, quality, and so on) still
//   apply, by asking DF's own check with the vanilla entry's byte set to 1
//   for that one call (test 17: an oak bed part took oak beds that the
//   pile's material and quality settings refused).

struct Entry {
    uint8_t  kind;         // 0
    uint8_t  flags;        // 1
    uint16_t bit;          // 2   MODULE: which per-pile bit
    uint32_t group_mask;   // 4   the pile's group flag that must be on
                           //     (PART: the vanilla entry's group)
    uint32_t vec_offset;   // 8   FOLLOW, PART: vector's offset in stockpile_settings
    uint32_t vec_index;    // 12  FOLLOW, PART: which byte of that vector
};                         // 16 bytes

// A pile: its settings' address (as DF passes it to the check) and its
// module entry bits. The address is only ever compared, never followed.
struct Pile {
    uint64_t settings;           // 0
    uint8_t  bits[PILE_BYTES];   // 8     a module row's value
    uint8_t  set[PILE_BYTES];    // 520   PART rows: 1 when the player set
                                 //       this part in this pile; 0 when it
                                 //       still follows its vanilla entry
};                               // 1032 bytes

// ---- MATERIAL ALIASES (layout 3) ----
// A material that files as another: a hidden twin (Making Fuel's fuel wood
// twin of oak, RM's stone twins) as its source (oak WOOD). For the length of
// one stockpile check the item is given the source material, so claims and
// DF's own check both see oak; the item's own fields are put back before
// the hook returns. Lua fills an open-addressing hash of from -> to pairs
// and, per item type, where the item keeps its material (the offsets of
// mat_type and mat_index in that item class; 0 means unknown, no alias).
struct AliasSlot {
    int16_t  from_mt;      // 0
    int16_t  to_mt;        // 2
    int32_t  from_mi;      // 4
    int32_t  to_mi;        // 8
    uint32_t used;         // 12  1 when the slot holds a pair
};                         // 16 bytes
struct MatOff {
    uint16_t mat_type;     // 0   offset of the int16 mat_type field
    uint16_t mat_index;    // 2   offset of the int32 mat_index field
};                         // 4 bytes

// ---- THE COLOUR ROWS (layout 5) ----
// One per Stockhook row shown in a settings list: which list it sits in,
// its group, and where its value is. ENTRY: a module or part entry's value
// in the pile (part_value, pile bit). BYTE: a byte of the pile's own
// settings (a moved material's row, shown in another list than DF's).
enum : uint8_t { CR_ENTRY = 0, CR_BYTE = 1 };
struct ColourRow {
    uint8_t  list;         // 0   stockpile_list value it is shown in
    uint8_t  kind;         // 1   CR_*
    uint16_t entry;        // 2   CR_ENTRY: index into entries[]
    uint32_t group_mask;   // 4   its group's flag
    uint32_t vec_offset;   // 8   CR_BYTE: vector's offset in stockpile_settings
    uint32_t vec_index;    // 12  CR_BYTE: which byte
};                         // 16 bytes

struct Block {
    // ---- HEADER, offset 0, 64 bytes ----
    char     magic[8];     // 0    "STKHOOK1"
    uint32_t layout;       // 8    LAYOUT
    uint32_t enabled;      // 12   Lua: 1 when the tables below are valid
    uint32_t n_claims;     // 16
    uint32_t n_entries;    // 20
    uint32_t n_piles;      // 24
    uint32_t hooked;       // 28   DLL: 1 when the detour is in place
    int64_t  calls;        // 32   DLL: every call
    int64_t  yes;          // 40   DLL: this DLL answered yes
    int64_t  no;           // 48   DLL: this DLL answered no
    int64_t  passed;       // 56   DLL: handed to DF's own function
    // ---- CLAIMS BY ITEM TYPE, offset 64 ----
    // claims[] is sorted by item type; a type's claims are
    // type_start[t] .. type_start[t] + type_count[t] - 1, most specific
    // first (the first match wins).
    uint32_t type_start[256];    // 64
    uint32_t type_count[256];    // 1088
    // ---- TABLES ----
    Claim    claims[MAX_CLAIMS];   // 2112
    Entry    entries[MAX_ENTRIES]; // 526400
    Pile     piles[MAX_PILES];     // 591936
    // ---- MATERIAL ALIASES, layout 3 ----
    MatOff    mat_off[256];        // 2705472  per item type
    uint32_t  n_alias;             // 2706496  pairs in the table (0: skip)
    uint32_t  alias_pad[3];        // 2706500
    AliasSlot aliases[ALIAS_SLOTS];// 2706512
    // ---- THE COLOUR ROWS, layout 5 ----
    // list_info[list]: that list's group flag; bit 31 set when the list is
    // a whole group (Food, Furniture ...), whose colour takes every row of
    // the group.
    uint32_t  list_info[N_LISTS];  // 2772048
    uint32_t  n_colour;            // 2772560
    uint32_t  colour_hooked;       // 2772564  DLL: 1 when the colour hook is in place
    int64_t   colour_calls;        // 2772568  DLL: every call
    ColourRow colour[MAX_COLOUR];  // 2772576
    // ---- THE AUTOMATIC TARGET AND THE LIST COUNT, layout 6 ----
    // Appended, so every offset above is unchanged.
    uint32_t  automatic;           // 2903648  DLL: 1 when hooked as a verified, unlisted build
    uint32_t  list_max;            // 2903652  DLL: the highest stockpile_list DF's colour
                                   //          function switches on (THE LIST COUNT); 0: unread
    uint32_t  colour_ok;           // 2903656  Lua: 1 when DFHack's stockpile_list covers list_max;
                                   //          the colour hook folds nothing while 0
    uint32_t  auto_pad;            // 2903660
};                                 // 2903664 bytes

#pragma pack(pop)

static_assert(sizeof(Claim) == 16, "Claim layout");
static_assert(sizeof(Entry) == 16, "Entry layout");
static_assert(sizeof(Pile) == 1032, "Pile layout");
static_assert(offsetof(Block, type_start) == 64, "Block layout");
static_assert(offsetof(Block, claims) == 2112, "Block layout");
static_assert(offsetof(Block, entries) == 526400, "Block layout");
static_assert(offsetof(Block, piles) == 591936, "Block layout");
static_assert(sizeof(AliasSlot) == 16, "AliasSlot layout");
static_assert(offsetof(Block, mat_off) == 2705472, "Block layout");
static_assert(offsetof(Block, n_alias) == 2706496, "Block layout");
static_assert(offsetof(Block, aliases) == 2706512, "Block layout");
static_assert(sizeof(ColourRow) == 16, "ColourRow layout");
static_assert(offsetof(Block, list_info) == 2772048, "Block layout");
static_assert(offsetof(Block, n_colour) == 2772560, "Block layout");
static_assert(offsetof(Block, colour) == 2772576, "Block layout");
static_assert(offsetof(Block, automatic) == 2903648, "Block layout");
static_assert(offsetof(Block, list_max) == 2903652, "Block layout");
static_assert(offsetof(Block, colour_ok) == 2903656, "Block layout");
static_assert(sizeof(Block) == 2903664, "Block layout");

static Block g_block;   // zeroed at load: enabled = 0 until Lua fills it

// =====================================================================
// STATE
// =====================================================================
typedef bool (*accept_fn)(void* settings, void* item, int32_t* out, uint8_t r9);
static accept_fn g_original = nullptr;


// ---- THE COLOUR HOOK ----
typedef int8_t (*state_fn)(void* settings, int32_t list);
static state_fn  g_colour_original = nullptr;

// =====================================================================
// READING DF'S DATA
// =====================================================================
typedef int16_t (*vf_i16)(void*);
typedef int32_t (*vf_i32)(void*);
static inline void* vslot(void* obj, size_t off) {
    uintptr_t vt = *(uintptr_t*)obj;
    return *(void**)(vt + off);
}

// One byte of a std::vector<char> (begin at +0, end at +8); past its end
// counts as 0, as DF's own code treats it.
static inline uint8_t vec_byte(const uint8_t* vec, size_t idx) {
    const uint8_t* b = *(const uint8_t* const*)(vec);
    const uint8_t* e = *(const uint8_t* const*)(vec + 8);
    if (!b || idx >= (size_t)(e - b)) return 0;
    return b[idx];
}

// A pile's module bit, looked up by the settings address DF passed:
// 1 or 0, or -1 for a settings block that is not a pile Lua listed (a
// hauling route stop, say). Callers treat -1 as off, except PART entries.
static inline int pile_bit(const void* settings, uint16_t bit) {
    uint64_t key = (uint64_t)(uintptr_t)settings;
    uint32_t n = g_block.n_piles;
    if (n > (uint32_t)MAX_PILES) n = MAX_PILES;
    for (uint32_t i = 0; i < n; i++) {
        if (g_block.piles[i].settings == key)
            return (g_block.piles[i].bits[bit >> 3] >> (bit & 7)) & 1;
    }
    return -1;
}


// A PART row's value in a pile: 1 or 0, or -1 for settings that are not a
// listed pile. A part the player never set in this pile FOLLOWS its vanilla
// entry live (its byte in the pile's settings), so a pile keeps no stored
// value for the hundreds of generated parts it never touched, and a part
// added later starts at the vanilla entry's value with nothing written.
static inline int part_value(const void* settings, const Entry& e) {
    if (e.bit >= PILE_BYTES * 8) return 0;
    uint64_t key = (uint64_t)(uintptr_t)settings;
    uint32_t n = g_block.n_piles;
    if (n > (uint32_t)MAX_PILES) n = MAX_PILES;
    for (uint32_t i = 0; i < n; i++) {
        const Pile& p = g_block.piles[i];
        if (p.settings == key) {
            uint16_t b = e.bit;
            if ((p.set[b >> 3] >> (b & 7)) & 1) return (p.bits[b >> 3] >> (b & 7)) & 1;
            return vec_byte((const uint8_t*)settings + e.vec_offset, e.vec_index) != 0;
        }
    }
    return -1;
}

// =====================================================================
// THE COLOUR HOOK
// =====================================================================
// The listed pile whose settings these are, or -1.
static inline int pile_index(const void* settings) {
    uint64_t key = (uint64_t)(uintptr_t)settings;
    uint32_t n = g_block.n_piles;
    if (n > (uint32_t)MAX_PILES) n = MAX_PILES;
    for (uint32_t i = 0; i < n; i++) if (g_block.piles[i].settings == key) return (int)i;
    return -1;
}

// A colour row's value in pile p: 1 or 0. A part the player never set
// follows its vanilla entry, as part_value reads it.
static inline int colour_value(const void* settings, const Pile& p, const ColourRow& r) {
    if (r.kind == CR_BYTE) return vec_byte((const uint8_t*)settings + r.vec_offset, r.vec_index) != 0;
    if (r.entry >= g_block.n_entries || r.entry >= MAX_ENTRIES) return 0;
    const Entry& e = g_block.entries[r.entry];
    uint16_t b = e.bit;
    if (b >= PILE_BYTES * 8) return 0;
    int v = (p.bits[b >> 3] >> (b & 7)) & 1;
    if ((e.flags & EF_PART) && !((p.set[b >> 3] >> (b & 7)) & 1))
        v = vec_byte((const uint8_t*)settings + e.vec_offset, e.vec_index) != 0;
    return v;
}

// DF's answer (0 none on, 1 some, 2 all), with the list's Stockhook rows
// in this pile folded in. A list (or group) with none of our rows, and any
// settings that are not a listed pile, keep DF's answer exactly. So does
// everything while Lua has not confirmed the list count (colour_ok, THE
// LIST COUNT): DF's numbering of lists and DFHack's must agree for
// list_info and the rows' lists to mean anything.
static int8_t colour_hook(void* settings, int32_t list) {
    int8_t r = g_colour_original(settings, list);
    g_block.colour_calls++;
    if (!g_block.enabled || !g_block.colour_ok || !settings || list < 0 || list >= N_LISTS) return r;
    uint32_t n = g_block.n_colour;
    if (n > (uint32_t)MAX_COLOUR) n = MAX_COLOUR;
    if (!n) return r;
    int pi = pile_index(settings);
    if (pi < 0) return r;
    const Pile& p = g_block.piles[pi];
    uint32_t info = g_block.list_info[list];
    bool whole_group = (info & 0x80000000u) != 0;
    uint32_t gm = info & 0x7FFFFFFFu;
    bool on = false, off = false;
    for (uint32_t i = 0; i < n && !(on && off); i++) {
        const ColourRow& c = g_block.colour[i];
        bool mine = whole_group ? (gm && (c.group_mask & gm)) : (c.list == (uint32_t)list);
        if (!mine) continue;
        if (colour_value(settings, p, c)) on = true; else off = true;
    }
    if (!on && !off) return r;
    // DF's 0 is "none of its entries on"; with ours on the list is mixed.
    bool any_on = (r != 0) || on;
    bool any_off = (r != 2) || off;
    if (!any_on) return 0;
    return any_off ? 1 : 2;
}

// =====================================================================
// THE HOOK
// =====================================================================
// Pass straight to DF's function.
static inline bool pass(void* s, void* it, int32_t* out, uint8_t r9) {
    g_block.passed++;
    return g_original(s, it, out, r9);
}

// The slot an alias for (mt, mi) would sit in, the same hash Lua fills
// (stockhook.lua, alias_hash).
static inline uint32_t alias_hash(int16_t mt, int32_t mi) {
    return (((uint32_t)(uint16_t)mt * 2654435761u) ^ ((uint32_t)mi * 40503u)) & (ALIAS_SLOTS - 1);
}

static bool decide(void* settings, void* item, int32_t* out, uint8_t r9);

static bool hook(void* settings, void* item, int32_t* out, uint8_t r9) {
    g_block.calls++;
    if (!g_block.enabled || !item || !settings) return pass(settings, item, out, r9);

    // ---- MATERIAL ALIAS ----
    // Only when Lua listed aliases and knows where this item type keeps its
    // material. The item's fields are rewritten for this call and put back.
    if (g_block.n_alias) {
        int16_t it = ((vf_i16)vslot(item, VT_GET_TYPE))(item);
        if (it >= 0 && it < 256) {
            const MatOff& mo = g_block.mat_off[it];
            if (mo.mat_type && mo.mat_index) {
                int16_t mt = ((vf_i16)vslot(item, VT_GET_MAT_TYPE))(item);
                int32_t mi = ((vf_i32)vslot(item, VT_GET_MAT_INDEX))(item);
                uint32_t h = alias_hash(mt, mi);
                for (int n = 0; n < ALIAS_SLOTS; n++, h = (h + 1) & (ALIAS_SLOTS - 1)) {
                    const AliasSlot& a = g_block.aliases[h];
                    if (!a.used) break;
                    if (a.from_mt == mt && a.from_mi == mi) {
                        int16_t* pmt = (int16_t*)((uint8_t*)item + mo.mat_type);
                        int32_t* pmi = (int32_t*)((uint8_t*)item + mo.mat_index);
                        // Only if the fields really hold the material the
                        // getters returned: a wrong offset is never written.
                        if (*pmt != mt || *pmi != mi) break;
                        *pmt = a.to_mt; *pmi = a.to_mi;
                        bool r = decide(settings, item, out, r9);
                        *pmt = mt; *pmi = mi;
                        return r;
                    }
                }
            }
        }
    }
    return decide(settings, item, out, r9);
}

// Everything below asks the item for its material through its getters, so
// an aliased item reads as its source throughout.
static bool decide(void* settings, void* item, int32_t* out, uint8_t r9) {

    // ---- CLAIMED TYPE? ----
    // One virtual call rules out every item type no claim names.
    int16_t it = ((vf_i16)vslot(item, VT_GET_TYPE))(item);
    if (it < 0 || it >= 256 || g_block.type_count[it] == 0) return pass(settings, item, out, r9);
    uint32_t start = g_block.type_start[it];
    uint32_t count = g_block.type_count[it];
    if (start + count > g_block.n_claims || start + count > (uint32_t)MAX_CLAIMS)
        return pass(settings, item, out, r9);

    // ---- THE FIRST CLAIM THAT MATCHES ----
    int16_t st = ((vf_i16)vslot(item, VT_GET_SUBTYPE))(item);
    int16_t mt = ((vf_i16)vslot(item, VT_GET_MAT_TYPE))(item);
    int32_t mi = ((vf_i32)vslot(item, VT_GET_MAT_INDEX))(item);
    auto matches = [&](const Claim& c) {
        return (c.subtype == -1 || c.subtype == st) &&
               (c.mat_type == -1 || c.mat_type == mt) &&
               (c.mat_index == mi || (c.mat_index == -1 && !(c.flags & CF_EXACT_INDEX)));
    };
    int entry = -1;
    uint32_t first_i = 0;
    for (uint32_t i = start; i < start + count; i++) {
        if (matches(g_block.claims[i])) { entry = g_block.claims[i].entry; first_i = i; break; }
    }
    if (entry < 0 || (uint32_t)entry >= g_block.n_entries || entry >= MAX_ENTRIES)
        return pass(settings, item, out, r9);

    // ---- PARTS ON EVERY AXIS (VANILLA_ITEM) ----
    // When the most specific claim is a VANILLA_ITEM part, EVERY matching
    // VANILLA_ITEM part decides together, through ONE call to DF's own
    // check in which each part's vanilla entry byte is set to the part's
    // own row (1 on, 0 off), then put back:
    //   * two axes of one group AND: an oak kindling under "Kindling" (a part
    //     of Tools) and "Oak" (a part of Wood), both in Finished goods, is
    //     taken only if both rows are on;
    //   * separate groups OR, as DF's own check does: an oak tool with
    //     Finished goods' "Oak" off but Furniture's "Oak" on can still be
    //     filed as furniture, and with Furniture's Wood on but its "Oak" off
    //     it cannot slip in through Furniture's Wood;
    //   * every other setting of the pile (quality, other lists) applies.
    // Claims that are not VANILLA_ITEM parts are not part of this; a pile
    // that is not listed (a route stop) is DF's alone, as without Stockhook.
    {
        const Entry& e0 = g_block.entries[entry];
        if ((e0.flags & EF_PART) && (e0.flags & EF_VANILLA_ITEM)) {
            const int MAXP = 16;
            int parts[MAXP]; int np = 0;
            for (uint32_t i = first_i; i < start + count && np < MAXP; i++) {
                const Claim& c = g_block.claims[i];
                if (!matches(c) || c.entry >= g_block.n_entries || c.entry >= MAX_ENTRIES) continue;
                const Entry& e = g_block.entries[c.entry];
                if (!((e.flags & EF_PART) && (e.flags & EF_VANILLA_ITEM))) continue;
                bool seen = false;
                for (int k = 0; k < np; k++) if (parts[k] == c.entry) seen = true;
                if (!seen) parts[np++] = c.entry;
            }
            // Each part's own row. -1 (not a listed pile): DF alone.
            uint8_t want[MAXP];
            for (int k = 0; k < np; k++) {
                int b = part_value(settings, g_block.entries[parts[k]]);
                if (b < 0) return pass(settings, item, out, r9);
                want[k] = (uint8_t)b;
            }
            // Each vanilla entry byte set to its part's row, DF asked, every
            // byte put back. A vector too short to hold its byte is left as
            // it is (DF reads past its end as 0, so that entry is off).
            uint8_t* where[MAXP]; uint8_t was[MAXP]; int nw = 0;
            for (int k = 0; k < np; k++) {
                const Entry& e = g_block.entries[parts[k]];
                uint8_t* vec = (uint8_t*)settings + e.vec_offset;
                uint8_t* bgn = *(uint8_t**)(vec);
                uint8_t* end = *(uint8_t**)(vec + 8);
                if (!bgn || e.vec_index >= (uint32_t)(end - bgn)) continue;
                uint8_t* w = bgn + e.vec_index;
                bool dup = false;   // two parts of one entry: on if either is
                for (int q = 0; q < nw; q++) if (where[q] == w) { dup = true; if (want[k]) *w = 1; }
                if (dup) continue;
                where[nw] = w; was[nw] = *w; *w = want[k]; nw++;
            }
            bool r = g_original(settings, item, out, r9);
            for (int k = nw - 1; k >= 0; k--) *where[k] = was[k];
            if (r == (r9 ? false : true)) g_block.yes++; else g_block.no++;
            return r;
        }
    }

    // ---- THE ENTRY DECIDES ----
    const Entry& e = g_block.entries[entry];
    uint32_t flags = *(const uint32_t*)settings;   // stockpile_settings.flags
    // A group_mask of 0 means the entry needs no group switched on. That is
    // how module rows are defined: in DF's settings screen a group is on
    // only while one of its vanilla entries is, so a pile holding nothing
    // but a module row has its group off (measured, test 3, 2026-11-01).
    bool group_on = e.group_mask == 0 || (flags & e.group_mask) != 0;
    bool yes = false;
    switch (e.kind) {
    case KIND_FOLLOW:
        yes = group_on && vec_byte((const uint8_t*)settings + e.vec_offset, e.vec_index) != 0;
        break;
    case KIND_MODULE: {
        int b = (e.flags & EF_PART) ? part_value(settings, e)
              : (e.bit < PILE_BYTES * 8 ? pile_bit(settings, e.bit) : 0);
        if (e.flags & EF_PART) {
            // Listed pile: the part's own bit, no group needed. Elsewhere:
            // the vanilla entry, exactly as a FOLLOW entry reads it.
            if (b >= 0) yes = b == 1;
            else yes = group_on && vec_byte((const uint8_t*)settings + e.vec_offset, e.vec_index) != 0;
        } else {
            yes = group_on && b == 1;
        }
        break;
    }
    case KIND_NEVER:
        yes = false;
        break;
    default:
        return pass(settings, item, out, r9);
    }
    if (!yes && (e.flags & EF_ALSO_VANILLA)) return pass(settings, item, out, r9);

    // Mirror DF's contract: *out starts at 0; accept returns (1 - r9),
    // reject returns 0.
    if (out) *out = 0;
    if (yes) { g_block.yes++; return r9 ? false : true; }
    g_block.no++;
    return false;
}

// =====================================================================
// LOGGING
// =====================================================================
// =====================================================================
// THE TARGETS, found at launch
// =====================================================================
// A pattern is hex bytes; ?? matches any byte (jump distances, frame sizes
// and the item vmethod offset, which move between builds). The first
// JMP_LEN bytes are never ?? : they are whole, position independent
// instructions, copied into the trampoline and put back at shutdown.
//
// bool settings_accepts(settings, item, int32_t* out, bool)
static const char* SIG_ACCEPT =
    "41 57 41 56 41 55 41 54 49 89 fc 48 89 f7 55 48 89 f5 53 48 83 ec ?? "
    "48 8b 06 48 89 14 24 89 4c 24 ?? ff 90 ?? ?? 00 00";
// int8_t list_state(settings, stockpile_list); the last ?? is the highest list
static const char* SIG_COLOUR =
    "f3 0f 1e fa 55 48 89 e5 41 57 41 56 41 55 41 54 53 48 81 ec ?? ?? 00 00 "
    "48 89 bd ?? ?? ff ff 64 48 8b 04 25 28 00 00 00 48 89 45 ?? 31 c0 83 fe ??";

struct Patch { uintptr_t addr; uint8_t sig[JMP_LEN]; uint8_t* tramp; bool on; };
static Patch p_accept = {}, p_colour = {};

// The executable's loaded segments.
struct Seg { const uint8_t* p; size_t n; bool exec; };
static Seg g_seg[16];
static int g_nseg = 0;

static FILE* g_log = nullptr;
static void log_line(const char* fmt, ...) {
    if (!g_log) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
}

// The first object dl_iterate_phdr visits is the executable.
static int find_segments(dl_phdr_info* info, size_t, void*) {
    for (int i = 0; i < info->dlpi_phnum && g_nseg < 16; i++) {
        const ElfW(Phdr)& ph = info->dlpi_phdr[i];
        if (ph.p_type != PT_LOAD || !(ph.p_flags & PF_R)) continue;
        g_seg[g_nseg++] = { (const uint8_t*)(info->dlpi_addr + ph.p_vaddr),
                            (size_t)ph.p_memsz, (ph.p_flags & PF_X) != 0 };
    }
    return 1;
}

static bool readable(uintptr_t a, size_t n) {
    for (int i = 0; i < g_nseg; i++) {
        uintptr_t lo = (uintptr_t)g_seg[i].p;
        if (a >= lo && n <= g_seg[i].n && a - lo <= g_seg[i].n - n) return true;
    }
    return false;
}

static size_t parse_sig(const char* s, uint8_t* sig, bool* any) {
    size_t n = 0;
    for (; *s; n++) {
        any[n] = *s == '?';
        sig[n] = any[n] ? 0 : (uint8_t)strtoul(s, nullptr, 16);
        s += 2;
        while (*s == ' ') s++;
    }
    return n;
}

// The pattern must occur exactly once in executable code.
static bool find_unique(const char* what, const char* pattern, Patch& p) {
    uint8_t sig[96]; bool any[96];
    size_t n = parse_sig(pattern, sig, any);
    int hits = 0;
    const uint8_t* found = nullptr;
    for (int i = 0; i < g_nseg; i++) {
        if (!g_seg[i].exec || g_seg[i].n < n) continue;
        const uint8_t* q = g_seg[i].p;
        const uint8_t* last = q + g_seg[i].n - n;
        while (q <= last && (q = (const uint8_t*)memchr(q, sig[0], last - q + 1))) {
            size_t k = 1;
            while (k < n && (any[k] || q[k] == sig[k])) k++;
            if (k == n) { hits++; found = q; }
            q++;
        }
    }
    if (hits != 1) {
        log_line("%s: pattern found %d times, need 1. NOT HOOKING.", what, hits);
        return false;
    }
    p.addr = (uintptr_t)found;
    memcpy(p.sig, found, JMP_LEN);
    log_line("%s: found at 0x%lx.", what, (unsigned long)p.addr);
    return true;
}

static bool find_bytes(uintptr_t from, size_t len, const void* what, size_t n) {
    return readable(from, len) && memmem((const void*)from, len, what, n);
}

// Next 8 byte aligned word equal to v, from address 'after'.
static uintptr_t find_word(uintptr_t v, uintptr_t after) {
    for (int i = 0; i < g_nseg; i++) {
        if (g_seg[i].exec) continue;
        uintptr_t a = ((uintptr_t)g_seg[i].p + 7) & ~(uintptr_t)7;
        uintptr_t end = (uintptr_t)g_seg[i].p + g_seg[i].n;
        for (; a + 8 <= end; a += 8)
            if (a > after && *(const uintptr_t*)a == v) return a;
    }
    return 0;
}

// The item_toolst vtable through DF's own RTTI: name -> typeinfo -> vtable.
// Its four getters must still sit in the slots the hook calls.
static bool verify_vtable() {
    static const char NAME[] = "\0" "11item_toolst";
    uintptr_t name = 0;
    for (int i = 0; i < g_nseg && !name; i++) {
        const void* q = memmem(g_seg[i].p, g_seg[i].n, NAME, sizeof NAME);
        if (q) name = (uintptr_t)q + 1;
    }
    uintptr_t at = name ? find_word(name, 0) : 0;
    if (!at) return false;
    uintptr_t ti = at - 8, ref = 0, vt = 0;
    while (!vt && (ref = find_word(ti, ref)))
        if (readable(ref - 8, 16) && *(const uintptr_t*)(ref - 8) == 0) vt = ref + 8;
    if (!vt || !readable(vt, VT_GET_MAT_INDEX + 8)) return false;

    auto body = [&](size_t off) -> const uint8_t* {
        uintptr_t f = *(const uintptr_t*)(vt + off);
        if (!readable(f, 16)) return nullptr;
        const uint8_t* c = (const uint8_t*)f;
        return memcmp(c, "\xf3\x0f\x1e\xfa", 4) ? c : c + 4;    // skip endbr64
    };
    const uint8_t* t  = body(VT_GET_TYPE);       // mov eax, TOOL (86); ret
    const uint8_t* st = body(VT_GET_SUBTYPE);    // mov rax, [rdi+itemdef]; movzx ...
    const uint8_t* mt = body(VT_GET_MAT_TYPE);   // movzx eax, word [rdi+a]; ret
    const uint8_t* mi = body(VT_GET_MAT_INDEX);  // mov eax, [rdi+a+4]; ret
    if (!t || !st || !mt || !mi) return false;
    if (memcmp(t, "\xb8\x56\x00\x00\x00\xc3", 6)) return false;
    if (memcmp(st, "\x48\x8b\x87", 3)) return false;
    if (memcmp(mt, "\x0f\xb7\x87", 3) || mt[7] != 0xc3) return false;
    if (memcmp(mi, "\x8b\x87", 2) || mi[6] != 0xc3) return false;
    uint32_t a, b;
    memcpy(&a, mt + 3, 4);
    memcpy(&b, mi + 2, 4);
    return b == a + 4;
}

// What the hook relies on inside DF's check: it still returns 1 - r9 on
// accept (r9 saved at the same stack byte the prologue wrote), and still
// asks items for their material through those slots.
static bool verify_accept() {
    // byte 33 of the pattern: the stack offset of mov [rsp+X], ecx
    uint8_t ret[] = { 0xb8,0x01,0,0,0, 0x2a,0x44,0x24, 0 };
    ret[8] = ((const uint8_t*)p_accept.addr)[33];
    return find_bytes(p_accept.addr, 0x1000, ret, sizeof ret)
        && find_bytes(p_accept.addr, 0x1000, "\xff\x50\x10", 3)
        && find_bytes(p_accept.addr, 0x1000, "\xff\x50\x18", 3);
}

// Everything checked before anything is patched. The colour function is
// optional: its address stays 0 when not found.
static bool find_targets() {
    if (!find_unique("stockpile check", SIG_ACCEPT, p_accept)) return false;
    if (!verify_accept()) { log_line("stockpile check changed inside. NOT HOOKING."); return false; }
    if (!verify_vtable()) { log_line("item vtable slots not as expected. NOT HOOKING."); return false; }
    if (!find_unique("colour", SIG_COLOUR, p_colour)) p_colour.addr = 0;
    return true;
}

static void write_abs_jmp(uint8_t* at, const void* dest) {
    at[0] = 0xFF; at[1] = 0x25;                 // jmp qword ptr [rip+0]
    at[2] = at[3] = at[4] = at[5] = 0x00;
    uint64_t d = (uint64_t)dest;
    memcpy(at + 6, &d, 8);
}

static bool write_code(uintptr_t addr, const uint8_t* bytes) {
    uintptr_t page = (uintptr_t)sysconf(_SC_PAGESIZE);
    uintptr_t lo = addr & ~(page - 1);
    size_t len = addr + JMP_LEN - lo;
    if (mprotect((void*)lo, len, PROT_READ | PROT_WRITE | PROT_EXEC)) {
        log_line("mprotect failed (%s).", strerror(errno));
        return false;
    }
    memcpy((void*)addr, bytes, JMP_LEN);
    __builtin___clear_cache((char*)addr, (char*)addr + JMP_LEN);
    mprotect((void*)lo, len, PROT_READ | PROT_EXEC);
    return true;
}

// The trampoline (DF's first instructions, then a jump back) is built and
// returned through 'original' before DF's function is patched.
template <typename F> static bool install(Patch& p, const void* dest, F& original) {
    if (memcmp((const void*)p.addr, p.sig, JMP_LEN)) {
        log_line("bytes at 0x%lx differ (another hook?). NOT HOOKING.", (unsigned long)p.addr);
        return false;
    }
    void* t = mmap(nullptr, 64, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (t == MAP_FAILED) { log_line("mmap failed. NOT HOOKING."); return false; }
    p.tramp = (uint8_t*)t;
    memcpy(p.tramp, p.sig, JMP_LEN);
    write_abs_jmp(p.tramp + JMP_LEN, (const void*)(p.addr + JMP_LEN));
    if (mprotect(t, 64, PROT_READ | PROT_EXEC)) { log_line("mprotect failed. NOT HOOKING."); return false; }
    original = (F)t;
    uint8_t jmp[JMP_LEN];
    write_abs_jmp(jmp, dest);
    return p.on = write_code(p.addr, jmp);
}

static void uninstall(Patch& p) {
    if (p.on && write_code(p.addr, p.sig)) p.on = false;
}

extern "C" __attribute__((visibility("default"))) void dfhooks_init() {
    g_log = fopen("stockhook.log", "w");
    log_line("Stockhook for Linux, layout %u.", LAYOUT);

    memcpy(g_block.magic, "STKHOOK1", 8);
    g_block.layout = LAYOUT;
    char addr[32];
    snprintf(addr, sizeof addr, "%llX", (unsigned long long)(uintptr_t)&g_block);
    if (setenv("STOCKHOOK_BLOCK", addr, 1)) log_line("could not publish STOCKHOOK_BLOCK.");
    else log_line("block published at 0x%s (%u bytes).", addr, (unsigned)sizeof(Block));

    if (!access("stockhook.disable", F_OK)) {
        log_line("stockhook.disable present. NOT HOOKING.");
        return;
    }
    dl_iterate_phdr(find_segments, nullptr);
    if (!find_targets()) return;
    bool hooked = install(p_accept, (const void*)&hook, g_original);
    g_block.hooked = hooked;
    log_line(hooked ? "hook installed." : "hook not installed.");
    if (hooked && p_colour.addr) {
        // cmp esi, N: the highest list; Lua checks DFHack knows them all.
        uint8_t last[96]; bool any[96];
        size_t n = parse_sig(SIG_COLOUR, last, any);
        g_block.list_max = ((const uint8_t*)p_colour.addr)[n - 1];
        g_block.colour_hooked = install(p_colour, (const void*)&colour_hook, g_colour_original);
        log_line(g_block.colour_hooked ? "colour hook installed." : "colour hook not installed.");
    }
}

extern "C" __attribute__((visibility("default"))) void dfhooks_shutdown() {
    g_block.enabled = 0;
    uninstall(p_colour);
    uninstall(p_accept);
    g_block.hooked = g_block.colour_hooked = 0;
    log_line("shutdown: calls %lld, yes %lld, no %lld, passed %lld; original bytes restored.",
        (long long)g_block.calls, (long long)g_block.yes,
        (long long)g_block.no, (long long)g_block.passed);
    if (g_log) { fclose(g_log); g_log = nullptr; }
}
