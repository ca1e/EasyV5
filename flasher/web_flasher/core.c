/*
 * core.c - WebAssembly core for the single-file offline STM32 DfuSe WebUSB
 * flasher.  Compiles to a dependency-free wasm32-freestanding module (no
 * imports, no libc, no malloc).
 *
 * The DfuSe protocol logic mirrors code4fukui/webdfu (core.ts / index.ts):
 *   - DfuSe memory descriptor parsing ("@Internal Flash /0x08000000/04*016Kg,...")
 *   - sector erase planning over the memory segments
 *   - SET_ADDRESS (0x21) / ERASE_SECTOR (0x41) / mass erase command frames
 *   - 2048-byte DOWNLOAD blocks with wValue=2
 *   - GETSTATUS state/status classification (dfuIDLE=2, DNLOAD_IDLE=5,
 *     MANIFEST_SYNC=6, MANIFEST=7 are "complete", dfuERROR=10)
 * plus the timing/sequence of the verified winusb_flasher.c: readback by
 * UPLOAD starting at wValue=2 and byte-exact verification in wasm.
 *
 * All functions are synchronous and side-effect free with respect to USB;
 * the JavaScript glue only performs WebUSB transfers and timers.
 */

#include <stdint.h>
#include <stddef.h>

#define WASM_EXPORT(name) __attribute__((export_name(name)))

#define FLASH_BASE 0x08000000u
#define FLASH_SIZE 0x80000u /* STM32F411xC/xE: 512 KiB */
#define FLASH_END (FLASH_BASE + FLASH_SIZE - 1u)
#define BLOCK_SIZE 2048u

#define INPUT_CAP (2048u * 1024u) /* enough for a HEX image of the full 512 KiB flash */
#define TEXT_CAP 1024u
#define IO_CAP 4096u
#define MAX_SEGMENTS 16u
#define MAX_ERASE 128u

#define SEG_READABLE 1u
#define SEG_ERASABLE 2u
#define SEG_WRITABLE 4u

#define DFU_STATE_IDLE 2u
#define DFU_STATE_DNLOAD_IDLE 5u
#define DFU_STATE_MANIFEST_SYNC 6u
#define DFU_STATE_MANIFEST 7u
#define DFU_STATE_ERROR 10u

typedef struct {
    uint32_t start;
    uint32_t end; /* exclusive */
    uint32_t sector_size;
    uint32_t flags; /* bit0 readable, bit1 erasable, bit2 writable */
} mem_segment;

static uint8_t g_input[INPUT_CAP];
static uint8_t g_image[FLASH_SIZE];
static uint8_t g_text[TEXT_CAP];
static uint8_t g_io[IO_CAP];
static uint8_t g_cmd[16];
static uint8_t g_error[256];
static uint32_t g_error_len;

static mem_segment g_segments[MAX_SEGMENTS];
static uint32_t g_segment_count;
static uint32_t g_erase_plan[MAX_ERASE];
static uint32_t g_erase_count;

static uint32_t g_image_base;
static uint32_t g_image_size;
static uint32_t g_block_count;

/* ------------------------------------------------------------------ */
/* Tiny freestanding runtime helpers                                  */
/* ------------------------------------------------------------------ */

__attribute__((noinline)) void *memset(void *dst, int value, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    size_t i;
    for (i = 0; i < n; i++)
        d[i] = (uint8_t)value;
    return dst;
}

__attribute__((noinline)) void *memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    size_t i;
    for (i = 0; i < n; i++)
        d[i] = s[i];
    return dst;
}

__attribute__((noinline)) void *memmove(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (d < s) {
        size_t i;
        for (i = 0; i < n; i++)
            d[i] = s[i];
    } else if (d > s) {
        size_t i = n;
        while (i > 0) {
            i--;
            d[i] = s[i];
        }
    }
    return dst;
}

__attribute__((noinline)) int memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *x = (const uint8_t *)a;
    const uint8_t *y = (const uint8_t *)b;
    size_t i;
    for (i = 0; i < n; i++) {
        if (x[i] != y[i])
            return (int)x[i] - (int)y[i];
    }
    return 0;
}

static void err_reset(void)
{
    g_error_len = 0;
    g_error[0] = 0;
}

static void err_add(const char *s)
{
    while (*s && g_error_len + 1 < sizeof(g_error))
        g_error[g_error_len++] = (uint8_t)*s++;
    g_error[g_error_len] = 0;
}

static void err_add_u32_dec(uint32_t v)
{
    char tmp[12];
    int n = 0;
    if (v == 0) {
        err_add("0");
        return;
    }
    while (v > 0 && n < (int)sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0) {
        char c[2];
        c[0] = tmp[--n];
        c[1] = 0;
        err_add(c);
    }
}

static int fail(const char *msg)
{
    err_reset();
    err_add(msg);
    return -1;
}

WASM_EXPORT("get_error_ptr") const uint8_t *get_error_ptr(void)
{
    return g_error;
}

WASM_EXPORT("get_error_len") uint32_t get_error_len(void)
{
    return g_error_len;
}

WASM_EXPORT("get_input_ptr") uint8_t *get_input_ptr(void)
{
    return g_input;
}

WASM_EXPORT("get_input_cap") uint32_t get_input_cap(void)
{
    return INPUT_CAP;
}

WASM_EXPORT("get_text_ptr") uint8_t *get_text_ptr(void)
{
    return g_text;
}

WASM_EXPORT("get_text_cap") uint32_t get_text_cap(void)
{
    return TEXT_CAP;
}

WASM_EXPORT("get_image_ptr") const uint8_t *get_image_ptr(void)
{
    if (g_image_size == 0 || g_image_base < FLASH_BASE)
        return g_image;
    return g_image + (g_image_base - FLASH_BASE);
}

WASM_EXPORT("get_image_base") uint32_t get_image_base(void)
{
    return g_image_base;
}

WASM_EXPORT("get_image_size") uint32_t get_image_size(void)
{
    return g_image_size;
}

WASM_EXPORT("get_io_ptr") uint8_t *get_io_ptr(void)
{
    return g_io;
}

WASM_EXPORT("get_io_cap") uint32_t get_io_cap(void)
{
    return IO_CAP;
}

/* ------------------------------------------------------------------ */
/* Firmware loading                                                    */
/* ------------------------------------------------------------------ */

static void reset_plan(void)
{
    g_block_count = 0;
    g_erase_count = 0;
}

/* Raw binary is written at `base` inside the 512 KiB internal-flash window. */
WASM_EXPORT("load_bin") int32_t load_bin(uint32_t len, uint32_t base)
{
    err_reset();
    reset_plan();
    g_image_base = 0;
    g_image_size = 0;

    if (len == 0) {
        return fail("BIN is empty");
    }
    if (len > FLASH_SIZE) {
        return fail("BIN is larger than 512 KiB flash");
    }
    if (base < FLASH_BASE || base > FLASH_END) {
        return fail("BIN base address is outside STM32 internal flash "
                    "(0x08000000..0x0807FFFF)");
    }
    if (len > (FLASH_END - base) + 1u) {
        return fail("BIN runs past the end of 512 KiB flash");
    }

    memset(g_image, 0xFF, sizeof(g_image));
    memcpy(g_image + (base - FLASH_BASE), g_input, len);
    g_image_base = base;
    g_image_size = len;
    return 0;
}

static int hex_nibble(uint8_t c)
{
    if (c >= '0' && c <= '9')
        return (int)(c - '0');
    if (c >= 'a' && c <= 'f')
        return (int)(c - 'a' + 10);
    if (c >= 'A' && c <= 'F')
        return (int)(c - 'A' + 10);
    return -1;
}

/*
 * Intel HEX -> g_image.  Record types 00 (data), 01 (EOF), 02/04 (segment /
 * linear base address) and 05 (start linear address, ignored).  Every record
 * checksum is validated.  Addresses outside 0x08000000..0x0807FFFF are
 * rejected.  Holes between records are filled with 0xFF.
 */
WASM_EXPORT("load_hex") int32_t load_hex(uint32_t len)
{
    uint8_t *buf = g_input;
    uint32_t p = 0;
    uint32_t line = 0;
    uint32_t ext = 0;
    uint32_t lo = 0xFFFFFFFFu;
    uint32_t hi = 0;
    uint32_t data_bytes = 0;
    int seen_eof = 0;
    int seen_record = 0;

    err_reset();
    reset_plan();
    g_image_base = 0;
    g_image_size = 0;

    if (len == 0)
        return fail("HEX is empty");
    if (len > INPUT_CAP)
        return fail("HEX is larger than the 2 MiB parser buffer");

    memset(g_image, 0xFF, sizeof(g_image));

    while (p < len) {
        uint32_t q;
        uint32_t count, addr, type;
        uint32_t sum = 0;
        uint8_t rec[260];
        uint32_t i, nbytes;
        int hi_n, lo_n;

        /* Skip leading whitespace / blank lines. */
        while (p < len && (buf[p] == '\r' || buf[p] == '\n' || buf[p] == ' ' || buf[p] == '\t'))
            p++;
        if (p >= len)
            break;

        line++;
        if (buf[p] != ':') {
            err_reset();
            err_add("HEX line ");
            err_add_u32_dec(line);
            err_add(": missing ':'");
            return -1;
        }
        p++;

        q = p;
        hi_n = hex_nibble(buf[q++]);
        lo_n = hex_nibble(buf[q++]);
        if (hi_n < 0 || lo_n < 0) {
            err_reset();
            err_add("HEX line ");
            err_add_u32_dec(line);
            err_add(": bad hex digit in byte count");
            return -1;
        }
        count = (uint32_t)((hi_n << 4) | lo_n);
        if (count > 255)
            return fail("HEX: record too long");

        /* Need 2 (addr) + 1 (type) + count (data) + 1 (checksum) bytes. */
        nbytes = 0;
        for (i = 0; i < 4u + count; i++) {
            int a, b;
            if (q + 1 >= len) {
                err_reset();
                err_add("HEX line ");
                err_add_u32_dec(line);
                err_add(": truncated record");
                return -1;
            }
            a = hex_nibble(buf[q]);
            b = hex_nibble(buf[q + 1]);
            if (a < 0 || b < 0) {
                err_reset();
                err_add("HEX line ");
                err_add_u32_dec(line);
                err_add(": bad hex digit");
                return -1;
            }
            rec[nbytes++] = (uint8_t)((a << 4) | b);
            q += 2;
        }
        /* Only whitespace / EOL may follow the checksum. */
        if (q < len && buf[q] != '\r' && buf[q] != '\n' && buf[q] != ' ' && buf[q] != '\t') {
            err_reset();
            err_add("HEX line ");
            err_add_u32_dec(line);
            err_add(": trailing garbage after checksum");
            return -1;
        }

        sum = count + rec[0] + rec[1] + rec[2];
        for (i = 0; i < count; i++)
            sum += rec[3 + i];
        sum += rec[3 + count];
        if ((sum & 0xFFu) != 0) {
            err_reset();
            err_add("HEX line ");
            err_add_u32_dec(line);
            err_add(": checksum mismatch");
            return -1;
        }

        addr = ((uint32_t)rec[0] << 8) | rec[1];
        type = rec[2];
        p = q;
        seen_record = 1;

        if (type == 0x00u) {
            for (i = 0; i < count; i++) {
                uint32_t abs_addr = ext + addr + i;
                if (abs_addr < FLASH_BASE || abs_addr > FLASH_END) {
                    err_reset();
                    err_add("HEX line ");
                    err_add_u32_dec(line);
                    err_add(": data address outside STM32 internal flash");
                    return -1;
                }
                g_image[abs_addr - FLASH_BASE] = rec[3 + i];
                if (abs_addr < lo)
                    lo = abs_addr;
                if (abs_addr > hi)
                    hi = abs_addr;
                data_bytes++;
            }
        } else if (type == 0x01u) {
            seen_eof = 1;
            break;
        } else if (type == 0x02u) {
            if (count != 2u) {
                err_reset();
                err_add("HEX line ");
                err_add_u32_dec(line);
                err_add(": bad extended segment address record");
                return -1;
            }
            ext = (((uint32_t)rec[3] << 8) | rec[4]) << 4;
        } else if (type == 0x04u) {
            if (count != 2u) {
                err_reset();
                err_add("HEX line ");
                err_add_u32_dec(line);
                err_add(": bad extended linear address record");
                return -1;
            }
            ext = (((uint32_t)rec[3] << 8) | rec[4]) << 16;
        } else if (type == 0x03u || type == 0x05u) {
            /* Start segment / linear address: not needed for DfuSe flashing. */
            if (count != 4u) {
                err_reset();
                err_add("HEX line ");
                err_add_u32_dec(line);
                err_add(": bad start address record");
                return -1;
            }
        } else {
            err_reset();
            err_add("HEX line ");
            err_add_u32_dec(line);
            err_add(": unsupported record type ");
            err_add_u32_dec(type);
            return -1;
        }
    }

    if (!seen_record)
        return fail("HEX contains no records");
    if (!seen_eof)
        return fail("HEX has no end-of-file record (:00000001FF)");
    if (data_bytes == 0 || lo > hi)
        return fail("HEX contains no data records");

    g_image_base = lo;
    g_image_size = hi - lo + 1u;
    return 0;
}

/* ------------------------------------------------------------------ */
/* DfuSe memory descriptor (reference: code4fukui/webdfu core.ts)      */
/* ------------------------------------------------------------------ */

static void skip_spaces(const uint8_t *b, uint32_t *p, uint32_t end)
{
    while (*p < end && (b[*p] == ' ' || b[*p] == '\t'))
        (*p)++;
}

static int parse_dec(const uint8_t *b, uint32_t *p, uint32_t end, uint32_t *out)
{
    uint32_t v = 0;
    uint32_t start = *p;
    while (*p < end && b[*p] >= '0' && b[*p] <= '9') {
        uint32_t d = (uint32_t)(b[*p] - '0');
        if (v > (0xFFFFFFFFu - d) / 10u)
            return -1;
        v = v * 10u + d;
        (*p)++;
    }
    if (*p == start)
        return -1;
    *out = v;
    return 0;
}

static int parse_hex32(const uint8_t *b, uint32_t *p, uint32_t end, uint32_t *out)
{
    uint32_t v = 0;
    uint32_t digits = 0;
    if (*p + 2 > end || b[*p] != '0' || (b[*p + 1] != 'x' && b[*p + 1] != 'X'))
        return -1;
    *p += 2;
    while (*p < end) {
        int n = hex_nibble(b[*p]);
        if (n < 0 || digits >= 8)
            break;
        v = (v << 4) | (uint32_t)n;
        digits++;
        (*p)++;
    }
    if (digits == 0)
        return -1;
    *out = v;
    return 0;
}

/*
 * Parse an ST DfuSe alternate-setting name such as
 *   "@Internal Flash   /0x08000000/04*016Kg,01*064Kg,03*128Kg"
 * or
 *   "@Option Bytes      /0x1FFFF800/01*016Be"
 * Segments: start += count * size * unit; properties a..g map to the
 * readable/erasable/writable bits exactly as in code4fukui/webdfu.
 */
WASM_EXPORT("set_memory_map") int32_t set_memory_map(uint32_t len)
{
    const uint8_t *b = g_text;
    uint32_t p = 0;
    uint32_t start = 0;

    err_reset();
    g_segment_count = 0;

    if (len == 0 || len >= TEXT_CAP)
        return fail("memory descriptor is empty or too long");

    skip_spaces(b, &p, len);
    if (p >= len || b[p] != '@')
        return fail("not a DfuSe memory descriptor (missing '@')");
    p++;
    while (p < len && b[p] != '/')
        p++;
    if (p >= len)
        return fail("not a DfuSe memory descriptor (missing '/')");
    p++; /* '/' */
    skip_spaces(b, &p, len);
    if (parse_hex32(b, &p, len, &start) != 0)
        return fail("DfuSe memory descriptor: bad base address");

    while (1) {
        uint32_t count, size, unit = 0, sector_size, flags, end_addr;
        uint8_t ch;

        skip_spaces(b, &p, len);
        if (p >= len)
            break;
        /* '/' introduces each descriptor group; ',' separates entries. */
        if (b[p] == '/' || b[p] == ',')
            p++;
        skip_spaces(b, &p, len);
        if (p >= len)
            break;

        if (parse_dec(b, &p, len, &count) != 0 || count == 0)
            return fail("DfuSe memory descriptor: bad sector count");
        skip_spaces(b, &p, len);
        if (p >= len || b[p] != '*')
            return fail("DfuSe memory descriptor: missing '*'");
        p++;
        skip_spaces(b, &p, len);
        if (parse_dec(b, &p, len, &size) != 0 || size == 0)
            return fail("DfuSe memory descriptor: bad sector size");
        skip_spaces(b, &p, len);
        if (p >= len)
            return fail("DfuSe memory descriptor: missing unit");
        ch = b[p];
        if (ch == 'B' || ch == 'b') {
            unit = 1u;
            p++;
        } else if (ch == 'K' || ch == 'k') {
            unit = 1024u;
            p++;
        } else if (ch == 'M' || ch == 'm') {
            unit = 1048576u;
            p++;
        } else if (ch == ' ') {
            unit = 1u;
        } else {
            return fail("DfuSe memory descriptor: bad unit (expected B/K/M)");
        }
        skip_spaces(b, &p, len);
        if (p >= len || b[p] < 'a' || b[p] > 'g')
            return fail("DfuSe memory descriptor: bad properties (expected a..g)");
        flags = (uint32_t)(b[p] - 'a' + 1);
        p++;

        if (size > 0xFFFFFFFFu / unit)
            return fail("DfuSe memory descriptor: sector size overflow");
        sector_size = size * unit;
        if (sector_size == 0)
            return fail("DfuSe memory descriptor: zero sector size");
        if (count > (0xFFFFFFFFu - start) / sector_size)
            return fail("DfuSe memory descriptor: address overflow");
        end_addr = start + count * sector_size;

        if (g_segment_count >= MAX_SEGMENTS)
            return fail("DfuSe memory descriptor: too many segments");
        g_segments[g_segment_count].start = start;
        g_segments[g_segment_count].end = end_addr;
        g_segments[g_segment_count].sector_size = sector_size;
        g_segments[g_segment_count].flags = flags;
        g_segment_count++;
        start = end_addr;
    }

    if (g_segment_count == 0)
        return fail("DfuSe memory descriptor: no segments");
    return 0;
}

/* Fallback map for STM32F411xC/xE (512 KiB), used when the device does not
 * expose an interface-name string descriptor.  Same layout as the verified
 * C flasher: 4 x 16 KiB + 1 x 64 KiB + 3 x 128 KiB, all readable/erasable/
 * writable ('g' = 7). */
WASM_EXPORT("use_f411_map") int32_t use_f411_map(void)
{
    static const uint32_t sectors[8][2] = {
        {0x08000000u, 0x4000u},  {0x08004000u, 0x4000u},
        {0x08008000u, 0x4000u},  {0x0800C000u, 0x4000u},
        {0x08010000u, 0x10000u}, {0x08020000u, 0x20000u},
        {0x08040000u, 0x20000u}, {0x08060000u, 0x20000u},
    };
    uint32_t i;
    err_reset();
    g_segment_count = 0;
    for (i = 0; i < 8; i++) {
        g_segments[i].start = sectors[i][0];
        g_segments[i].sector_size = sectors[i][1];
        g_segments[i].end = sectors[i][0] + sectors[i][1];
        g_segments[i].flags = SEG_READABLE | SEG_ERASABLE | SEG_WRITABLE;
        g_segment_count++;
    }
    return 0;
}

WASM_EXPORT("get_segment_count") uint32_t get_segment_count(void)
{
    return g_segment_count;
}

WASM_EXPORT("get_segment_start") uint32_t get_segment_start(uint32_t i)
{
    return i < g_segment_count ? g_segments[i].start : 0;
}

WASM_EXPORT("get_segment_end") uint32_t get_segment_end(uint32_t i)
{
    return i < g_segment_count ? g_segments[i].end : 0;
}

WASM_EXPORT("get_segment_sector_size") uint32_t get_segment_sector_size(uint32_t i)
{
    return i < g_segment_count ? g_segments[i].sector_size : 0;
}

WASM_EXPORT("get_segment_flags") uint32_t get_segment_flags(uint32_t i)
{
    return i < g_segment_count ? g_segments[i].flags : 0;
}

/* ------------------------------------------------------------------ */
/* Erase / block planning                                              */
/* ------------------------------------------------------------------ */

static int find_segment(uint32_t addr)
{
    uint32_t i;
    for (i = 0; i < g_segment_count; i++) {
        if (addr >= g_segments[i].start && addr < g_segments[i].end)
            return (int)i;
    }
    return -1;
}

static void addr_error(const char *prefix, uint32_t addr)
{
    static const char hex[] = "0123456789ABCDEF";
    char tmp[11];
    int i;
    err_reset();
    err_add(prefix);
    err_add(" 0x");
    tmp[0] = '0';
    tmp[1] = 'x';
    for (i = 0; i < 8; i++)
        tmp[2 + i] = hex[(addr >> (28 - 4 * i)) & 0xFu];
    tmp[10] = 0;
    err_add(tmp + 2);
}

/*
 * Plan the erase list for [image_base, image_base + image_size), using the
 * DfuSe memory map like code4fukui/webdfu erase(): walk sector by sector,
 * emit one ERASE_SECTOR address per erasable sector, skip non-erasable
 * regions.  Also checks that every download block lies in writable memory.
 */
WASM_EXPORT("build_erase_plan") int32_t build_erase_plan(void)
{
    uint32_t addr, last;
    int seg;

    err_reset();
    reset_plan();

    if (g_image_size == 0)
        return fail("no firmware image loaded");
    if (g_segment_count == 0)
        return fail("no DfuSe memory map available");

    seg = find_segment(g_image_base);
    if (seg < 0) {
        addr_error("firmware base is outside the DfuSe memory map:", g_image_base);
        return -1;
    }
    /* Align down to the start of the containing sector. */
    addr = g_segments[seg].start +
           ((g_image_base - g_segments[seg].start) / g_segments[seg].sector_size) *
               g_segments[seg].sector_size;
    last = g_image_base + g_image_size - 1u;
    if (last < g_image_base)
        return fail("image range overflow");

    while (addr <= last) {
        seg = find_segment(addr);
        if (seg < 0) {
            addr_error("firmware range is outside the DfuSe memory map:", addr);
            return -1;
        }
        if ((g_segments[seg].flags & SEG_ERASABLE) == 0) {
            /* Skip non-erasable regions, as the reference implementation does. */
            addr = g_segments[seg].end;
            if (addr == 0)
                break;
            continue;
        }
        if (g_erase_count >= MAX_ERASE)
            return fail("erase plan has too many sectors");
        g_erase_plan[g_erase_count++] = addr;
        if (addr > 0xFFFFFFFFu - g_segments[seg].sector_size)
            break;
        addr += g_segments[seg].sector_size;
    }

    g_block_count = (g_image_size + BLOCK_SIZE - 1u) / BLOCK_SIZE;
    if (g_block_count == 0)
        return fail("firmware is empty");

    {
        uint32_t i;
        for (i = 0; i < g_block_count; i++) {
            uint32_t baddr = g_image_base + i * BLOCK_SIZE;
            uint32_t blen = g_image_size - i * BLOCK_SIZE;
            uint32_t bend;
            int s0, s1;
            if (blen > BLOCK_SIZE)
                blen = BLOCK_SIZE;
            bend = baddr + blen - 1u;
            s0 = find_segment(baddr);
            s1 = find_segment(bend);
            if (s0 < 0 || s1 < 0) {
                addr_error("download block is outside the DfuSe memory map:", baddr);
                return -1;
            }
            if ((g_segments[s0].flags & SEG_WRITABLE) == 0 ||
                (g_segments[s1].flags & SEG_WRITABLE) == 0) {
                addr_error("download block is in non-writable memory:", baddr);
                return -1;
            }
        }
    }
    return 0;
}

WASM_EXPORT("get_erase_count") uint32_t get_erase_count(void)
{
    return g_erase_count;
}

WASM_EXPORT("get_erase_addr") uint32_t get_erase_addr(uint32_t i)
{
    return i < g_erase_count ? g_erase_plan[i] : 0;
}

WASM_EXPORT("get_block_count") uint32_t get_block_count(void)
{
    return g_block_count;
}

WASM_EXPORT("get_block_addr") uint32_t get_block_addr(uint32_t i)
{
    return i < g_block_count ? g_image_base + i * BLOCK_SIZE : 0;
}

WASM_EXPORT("get_block_len") uint32_t get_block_len(uint32_t i)
{
    uint32_t remaining;
    if (i >= g_block_count)
        return 0;
    remaining = g_image_size - i * BLOCK_SIZE;
    return remaining > BLOCK_SIZE ? BLOCK_SIZE : remaining;
}

WASM_EXPORT("get_block_ptr") uint32_t get_block_ptr(uint32_t i)
{
    if (i >= g_block_count)
        return 0;
    return (uint32_t)(uintptr_t)(g_image + (g_image_base - FLASH_BASE) + i * BLOCK_SIZE);
}

/* ------------------------------------------------------------------ */
/* DfuSe command frames                                                */
/* ------------------------------------------------------------------ */

WASM_EXPORT("get_cmd_ptr") uint8_t *get_cmd_ptr(void)
{
    return g_cmd;
}

/* SET_ADDRESS (0x21) + LE32 address, 5 bytes, sent as DNLOAD wValue=0. */
WASM_EXPORT("cmd_set_address") uint32_t cmd_set_address(uint32_t addr)
{
    g_cmd[0] = 0x21;
    g_cmd[1] = (uint8_t)(addr & 0xFFu);
    g_cmd[2] = (uint8_t)((addr >> 8) & 0xFFu);
    g_cmd[3] = (uint8_t)((addr >> 16) & 0xFFu);
    g_cmd[4] = (uint8_t)((addr >> 24) & 0xFFu);
    return 5;
}

/* ERASE_SECTOR (0x41) + LE32 sector address, 5 bytes, DNLOAD wValue=0. */
WASM_EXPORT("cmd_erase_sector") uint32_t cmd_erase_sector(uint32_t addr)
{
    g_cmd[0] = 0x41;
    g_cmd[1] = (uint8_t)(addr & 0xFFu);
    g_cmd[2] = (uint8_t)((addr >> 8) & 0xFFu);
    g_cmd[3] = (uint8_t)((addr >> 16) & 0xFFu);
    g_cmd[4] = (uint8_t)((addr >> 24) & 0xFFu);
    return 5;
}

/* Mass erase (0x41) with no address, 1 byte, DNLOAD wValue=0. */
WASM_EXPORT("cmd_erase_mass") uint32_t cmd_erase_mass(void)
{
    g_cmd[0] = 0x41;
    return 1;
}

/* GET_COMMANDS (0x00), 1 byte; optional DfuSe query from the reference. */
WASM_EXPORT("cmd_get_commands") uint32_t cmd_get_commands(void)
{
    g_cmd[0] = 0x00;
    return 1;
}

/* ------------------------------------------------------------------ */
/* GETSTATUS classification and readback verification                  */
/* ------------------------------------------------------------------ */

/*
 * Returns:
 *   0 = complete/OK : bStatus == 0 and bState in {idle 2, dnload_idle 5,
 *                     manifest_sync 6, manifest 7}
 *   1 = busy        : bStatus == 0, any other state except dfuERROR
 *   2 = error       : bStatus != 0 or state == dfuERROR (10)
 * Matches winusb_flasher's poll_complete() acceptance set and the state
 * machine constants in code4fukui/webdfu.
 */
WASM_EXPORT("status_classify") uint32_t status_classify(uint32_t status, uint32_t state)
{
    if (status != 0u)
        return 2u;
    if (state == DFU_STATE_ERROR)
        return 2u;
    if (state == DFU_STATE_IDLE || state == DFU_STATE_DNLOAD_IDLE ||
        state == DFU_STATE_MANIFEST_SYNC || state == DFU_STATE_MANIFEST)
        return 0u;
    return 1u;
}

/*
 * Compare one UPLOAD block (already copied by JS into g_io) with the firmware
 * image.  Returns 0 on match, the 1-based offset of the first mismatch,
 * -1 on wrong length, -2 on bad block index.
 */
WASM_EXPORT("verify_block") int32_t verify_block(uint32_t block_index, uint32_t len)
{
    uint32_t expected;
    uint32_t i;
    const uint8_t *exp;

    if (block_index >= g_block_count)
        return -2;
    expected = get_block_len(block_index);
    if (len != expected)
        return -1;
    exp = g_image + (g_image_base - FLASH_BASE) + block_index * BLOCK_SIZE;
    for (i = 0; i < len; i++) {
        if (g_io[i] != exp[i])
            return (int32_t)(i + 1u);
    }
    return 0;
}
