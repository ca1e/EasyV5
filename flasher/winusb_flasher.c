/*
 * winusb_flasher.c - minimal WinUSB DfuSe flasher replicating the EasyCon
 * firmware tool's flashing sequence for STM32 ROM DFU (0483:df11).
 *
 * Build (MinGW-w64):
 *   gcc -O2 -Wall -Wextra -municode -o winusb_flasher.exe winusb_flasher.c ^
 *       -lsetupapi -lwinusb -lole32
 *
 * Wire sequence (same as EasyCon):
 *   1. GETSTATUS / CLRSTATUS / ABORT until dfuIDLE
 *   2. optional mass erase (DNLOAD wValue=0, 1 byte 0x41) OR
 *      page erases for every STM32F411 flash sector the image touches
 *      (DNLOAD wValue=0, 5 bytes 0x41 + LE32 sector start address),
 *      polling GETSTATUS.  For firmware <= 64 KiB this is the same four
 *      16 KiB pages at 0x08000000/4000/8000/C000 that EasyCon erases.
 *   3. for each <=2048-byte block:
 *        SET_ADDRESS (DNLOAD wValue=0, 5 bytes 0x21 + LE32 address)
 *        DNLOAD wValue=2 with data, then poll GETSTATUS
 *   4. read back the image via UPLOAD (wValue starts at 2) and compare
 *   5. ensure_idle, SET_ADDRESS 0x08000000, zero-length DNLOAD wValue=0,
 *      one GETSTATUS (unless --no-start)
 *
 * GETSTATUS polling: accept bStatus==0 and bState in {2,5,6,7}; sleep
 * max(bwPollTimeout, 1) ms while busy.  This is deliberately synchronous
 * WinUsb_ControlTransfer with lpOverlapped=NULL, like EasyCon.
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <setupapi.h>
#include <winusb.h>
#include <usb100.h>
#include <objbase.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define ST_VID 0x0483
#define ST_PID 0xDF11

#define FLASH_BASE 0x08000000u
#define CHUNK_SIZE 0x800u
#define MAX_FIRMWARE_SIZE 0x80000u   /* STM32F411xC/xE: 512 KiB flash */

#define DFU_REQUEST_DNLOAD 1
#define DFU_REQUEST_UPLOAD 2
#define DFU_REQUEST_GETSTATUS 3
#define DFU_REQUEST_CLRSTATUS 4
#define DFU_REQUEST_ABORT 6

#define DFU_STATE_IDLE 2
#define DFU_STATE_DNLOAD_IDLE 5
#define DFU_STATE_MANIFEST_SYNC 6
#define DFU_STATE_MANIFEST 7
#define DFU_STATE_ERROR 10

static const GUID GUID_USB_DEVICE = {
    0xA5DCBF10, 0x6530, 0x11D2, {0x90, 0x1F, 0x00, 0xC0, 0x4F, 0xB9, 0x51, 0xED}
};

typedef struct {
    HANDLE device_handle;
    WINUSB_INTERFACE_HANDLE iface;
    int verbose;
    int opened;
} dfu_ctx;

typedef struct {
    uint8_t bStatus;
    uint32_t bwPollTimeout;
    uint8_t bState;
    uint8_t iString;
} dfu_status;

/* STM32F411xC/xE flash sector layout (512 KiB). */
typedef struct {
    uint32_t start;
    uint32_t size;
} flash_sector;

static const flash_sector f411_sectors[] = {
    {0x08000000u, 0x4000u},   /* sector 0: 16 KiB */
    {0x08004000u, 0x4000u},   /* sector 1 */
    {0x08008000u, 0x4000u},   /* sector 2 */
    {0x0800C000u, 0x4000u},   /* sector 3 */
    {0x08010000u, 0x10000u},  /* sector 4: 64 KiB */
    {0x08020000u, 0x20000u},  /* sector 5: 128 KiB */
    {0x08040000u, 0x20000u},  /* sector 6 */
    {0x08060000u, 0x20000u},  /* sector 7 */
};

#define F411_SECTOR_COUNT (sizeof(f411_sectors) / sizeof(f411_sectors[0]))
#define FLASH_END (FLASH_BASE + MAX_FIRMWARE_SIZE - 1u)

static void print_wpath(const WCHAR *path)
{
    char buf[2048];
    int n = WideCharToMultiByte(CP_ACP, 0, path, -1, buf, (int)sizeof(buf), NULL, NULL);
    if (n > 0)
        printf("%s", buf);
    else
        printf("<path>");
}

static const char *winerr_name(DWORD err)
{
    switch (err) {
    case ERROR_GEN_FAILURE:
        return "ERROR_GEN_FAILURE (device STALL / command failed)";
    case ERROR_IO_DEVICE:
        return "ERROR_IO_DEVICE";
    case ERROR_SEM_TIMEOUT:
        return "ERROR_SEM_TIMEOUT";
    case ERROR_ACCESS_DENIED:
        return "ERROR_ACCESS_DENIED";
    case ERROR_FILE_NOT_FOUND:
        return "ERROR_FILE_NOT_FOUND";
    case ERROR_INVALID_HANDLE:
        return "ERROR_INVALID_HANDLE (not a WinUSB device handle)";
    case ERROR_NOT_SUPPORTED:
        return "ERROR_NOT_SUPPORTED";
    case ERROR_BAD_COMMAND:
        return "ERROR_BAD_COMMAND";
    default:
        return "Win32 error";
    }
}

static void print_winerr(const char *what, DWORD err)
{
    fprintf(stderr, "%s failed: GetLastError=%lu (%s)\n", what, (unsigned long)err, winerr_name(err));
}

static void dfu_close(dfu_ctx *ctx)
{
    if (ctx->iface) {
        WinUsb_Free(ctx->iface);
        ctx->iface = NULL;
    }
    if (ctx->device_handle && ctx->device_handle != INVALID_HANDLE_VALUE) {
        CloseHandle(ctx->device_handle);
        ctx->device_handle = NULL;
    }
    ctx->opened = 0;
}

static int ctrl_out(dfu_ctx *ctx, uint8_t request_type, uint8_t request,
                    uint16_t value, uint16_t index, const void *data, uint16_t length)
{
    WINUSB_SETUP_PACKET setup;
    ULONG transferred = 0;
    static uint8_t dummy = 0;
    PUCHAR buffer = (PUCHAR)(uintptr_t)data;

    /* Like EasyCon, pass a non-NULL dummy pointer for zero-length requests. */
    if (!buffer)
        buffer = &dummy;

    setup.RequestType = request_type;
    setup.Request = request;
    setup.Value = value;
    setup.Index = index;
    setup.Length = length;

    if (!WinUsb_ControlTransfer(ctx->iface, setup, buffer, length, &transferred, NULL)) {
        DWORD err = GetLastError();
        fprintf(stderr,
                "control OUT failed: bmRequestType=0x%02X bRequest=%u wValue=%u wLength=%u : ",
                request_type, request, value, length);
        print_winerr("WinUsb_ControlTransfer", err);
        return 0;
    }
    if (transferred != length) {
        fprintf(stderr,
                "control OUT short transfer: bRequest=%u wValue=%u sent=%lu/%u\n",
                request, value, (unsigned long)transferred, length);
        return 0;
    }
    return 1;
}

static int ctrl_in(dfu_ctx *ctx, uint8_t request_type, uint8_t request,
                   uint16_t value, uint16_t index, void *data, uint16_t length,
                   ULONG *out_transferred)
{
    WINUSB_SETUP_PACKET setup;
    ULONG transferred = 0;

    setup.RequestType = request_type;
    setup.Request = request;
    setup.Value = value;
    setup.Index = index;
    setup.Length = length;

    if (!WinUsb_ControlTransfer(ctx->iface, setup, (PUCHAR)data, length, &transferred, NULL)) {
        DWORD err = GetLastError();
        fprintf(stderr,
                "control IN failed: bmRequestType=0x%02X bRequest=%u wValue=%u wLength=%u : ",
                request_type, request, value, length);
        print_winerr("WinUsb_ControlTransfer", err);
        return 0;
    }
    if (out_transferred)
        *out_transferred = transferred;
    return 1;
}

static int dfu_get_status(dfu_ctx *ctx, dfu_status *st)
{
    uint8_t buf[6] = {0};
    ULONG got = 0;

    if (!ctrl_in(ctx, 0xA1, DFU_REQUEST_GETSTATUS, 0, 0, buf, sizeof(buf), &got))
        return 0;
    if (got != sizeof(buf)) {
        fprintf(stderr, "GETSTATUS returned %lu bytes, expected 6\n", (unsigned long)got);
        return 0;
    }

    st->bStatus = buf[0];
    st->bwPollTimeout = (uint32_t)buf[1] | ((uint32_t)buf[2] << 8) | ((uint32_t)buf[3] << 16);
    st->bState = buf[4];
    st->iString = buf[5];

    if (ctx->verbose) {
        printf("  GETSTATUS raw=%02X %02X %02X %02X %02X %02X -> status=%u timeout=%ums state=%u\n",
               buf[0], buf[1], buf[2], buf[3], buf[4], buf[5],
               st->bStatus, (unsigned)st->bwPollTimeout, st->bState);
        fflush(stdout);
    }
    return 1;
}

static int dfu_clrstatus(dfu_ctx *ctx)
{
    return ctrl_out(ctx, 0x21, DFU_REQUEST_CLRSTATUS, 0, 0, NULL, 0);
}

static int dfu_abort(dfu_ctx *ctx)
{
    return ctrl_out(ctx, 0x21, DFU_REQUEST_ABORT, 0, 0, NULL, 0);
}

static int dfu_dnload(dfu_ctx *ctx, uint16_t value, const void *data, uint16_t length)
{
    return ctrl_out(ctx, 0x21, DFU_REQUEST_DNLOAD, value, 0, data, length);
}

static int dfu_upload(dfu_ctx *ctx, uint16_t value, void *data, uint16_t length, ULONG *got)
{
    return ctrl_in(ctx, 0xA1, DFU_REQUEST_UPLOAD, value, 0, data, length, got);
}

static int status_is_complete(const dfu_status *st)
{
    if (st->bStatus != 0)
        return 0;
    return st->bState == DFU_STATE_IDLE ||
           st->bState == DFU_STATE_DNLOAD_IDLE ||
           st->bState == DFU_STATE_MANIFEST_SYNC ||
           st->bState == DFU_STATE_MANIFEST;
}

/* Poll GETSTATUS until bStatus==0 and bState is one of 2/5/6/7.
 * Sleep max(bwPollTimeout, 1) ms between busy polls, matching EasyCon. */
static int poll_complete(dfu_ctx *ctx, const char *phase, int timeout_seconds)
{
    ULONGLONG deadline = GetTickCount64() + (ULONGLONG)timeout_seconds * 1000ULL;
    dfu_status st;
    unsigned polls = 0;

    for (;;) {
        if (!dfu_get_status(ctx, &st)) {
            fprintf(stderr, "%s: GETSTATUS failed\n", phase);
            return 0;
        }
        polls++;
        if (status_is_complete(&st)) {
            if (ctx->verbose)
                printf("  %s: complete after %u poll(s), state=%u\n", phase, polls, st.bState);
            return 1;
        }
        if (st.bStatus != 0) {
            fprintf(stderr, "%s: device error status=%u state=%u\n", phase, st.bStatus, st.bState);
            return 0;
        }

        ULONGLONG now = GetTickCount64();
        if (now >= deadline) {
            fprintf(stderr, "%s: timeout (last state=%u, status=%u, polls=%u)\n",
                    phase, st.bState, st.bStatus, polls);
            return 0;
        }
        ULONGLONG remaining = deadline - now;
        ULONGLONG wait = st.bwPollTimeout;
        if (wait == 0)
            wait = 1;
        if (wait > remaining)
            wait = remaining;
        if (ctx->verbose)
            printf("  %s: busy state=%u, sleeping %llu ms\n", phase, st.bState,
                   (unsigned long long)wait);
        Sleep((DWORD)wait);
    }
}

static int ensure_idle(dfu_ctx *ctx)
{
    dfu_status st;
    int attempt;

    for (attempt = 0; attempt < 5; attempt++) {
        if (!dfu_get_status(ctx, &st)) {
            fprintf(stderr, "ensure_idle: GETSTATUS failed\n");
            return 0;
        }
        if (ctx->verbose)
            printf("  ensure_idle[%d]: state=%u status=%u\n", attempt + 1, st.bState, st.bStatus);

        if (st.bState == DFU_STATE_ERROR) {
            if (!dfu_clrstatus(ctx)) {
                fprintf(stderr, "ensure_idle: CLRSTATUS failed\n");
                return 0;
            }
            continue;
        }
        if (st.bState == DFU_STATE_IDLE)
            return 1;
        if (!dfu_abort(ctx)) {
            fprintf(stderr, "ensure_idle: ABORT failed\n");
            return 0;
        }
    }
    fprintf(stderr, "ensure_idle: could not reach dfuIDLE after 5 attempts (last state=%u)\n",
            st.bState);
    return 0;
}

static int special_command(dfu_ctx *ctx, const char *name, uint8_t command,
                           uint32_t address, int one_byte)
{
    uint8_t buf[5];
    uint16_t length;

    buf[0] = command;
    if (one_byte) {
        length = 1;
    } else {
        buf[1] = (uint8_t)(address & 0xFF);
        buf[2] = (uint8_t)((address >> 8) & 0xFF);
        buf[3] = (uint8_t)((address >> 16) & 0xFF);
        buf[4] = (uint8_t)((address >> 24) & 0xFF);
        length = 5;
    }

    if (ctx->verbose)
        printf("%s 0x%08X (%s command, len=%u)\n", name, address,
               one_byte ? "mass erase" : "page erase/address", length);

    if (!dfu_dnload(ctx, 0, buf, length)) {
        fprintf(stderr, "%s: DNLOAD failed\n", name);
        return 0;
    }
    return poll_complete(ctx, name, 90);
}

static int set_address(dfu_ctx *ctx, uint32_t address)
{
    return special_command(ctx, "SET_ADDRESS", 0x21, address, 0);
}

/* Case-insensitive check for "vid_0483" and "pid_df11" in a USB interface path.
 * Only paths that explicitly name the STM32 ROM DFU device are ever opened. */
static int path_has_stm32_dfu(const WCHAR *path)
{
    WCHAR lower[1024];
    size_t i;

    for (i = 0; i < 1023 && path[i]; i++) {
        WCHAR c = path[i];
        if (c >= L'A' && c <= L'Z')
            c = (WCHAR)(c - L'A' + L'a');
        lower[i] = c;
    }
    lower[i] = 0;
    return wcsstr(lower, L"vid_0483") != NULL && wcsstr(lower, L"pid_df11") != NULL;
}

/* Enumerate present USB device interfaces (GUID_DEVINTERFACE_USB_DEVICE) and
 * open the one whose device path is USB\VID_0483&PID_DF11.  Other USB devices
 * (hubs, HID, audio, ...) are never touched.  Works regardless of which
 * DeviceInterfaceGUID the installed INF registered for the DFU interface. */
static int find_and_open_device(dfu_ctx *ctx)
{
    HDEVINFO set;
    DWORD index;
    unsigned matched = 0;
    DWORD last_err = 0;
    WCHAR last_path[1024] = L"";

    set = SetupDiGetClassDevsW(&GUID_USB_DEVICE, NULL, NULL,
                               DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "SetupDiGetClassDevsW failed (err=%lu)\n",
                (unsigned long)GetLastError());
        return 0;
    }

    for (index = 0;; index++) {
        SP_DEVICE_INTERFACE_DATA idata;
        DWORD need = 0;
        SP_DEVICE_INTERFACE_DETAIL_DATA_W *detail;
        HANDLE handle;
        WINUSB_INTERFACE_HANDLE iface = NULL;
        USB_DEVICE_DESCRIPTOR desc;
        ULONG got = 0;

        ZeroMemory(&idata, sizeof(idata));
        idata.cbSize = sizeof(idata);
        if (!SetupDiEnumDeviceInterfaces(set, NULL, &GUID_USB_DEVICE, index, &idata)) {
            if (GetLastError() == ERROR_NO_MORE_ITEMS)
                break;
            continue;
        }

        SetupDiGetDeviceInterfaceDetailW(set, &idata, NULL, 0, &need, NULL);
        if (need == 0)
            continue;

        detail = (SP_DEVICE_INTERFACE_DETAIL_DATA_W *)malloc(need);
        if (!detail)
            continue;
        detail->cbSize = sizeof(*detail);
        if (!SetupDiGetDeviceInterfaceDetailW(set, &idata, detail, need, NULL, NULL)) {
            free(detail);
            continue;
        }

        if (!path_has_stm32_dfu(detail->DevicePath)) {
            free(detail);
            continue;
        }

        matched++;
        wcsncpy(last_path, detail->DevicePath, 1023);
        last_path[1023] = 0;

        /* WinUSB requires an overlapped-capable handle: opening without
         * FILE_FLAG_OVERLAPPED makes WinUsb_Initialize fail with
         * ERROR_INVALID_HANDLE (6).  All WinUsb_* calls still pass
         * lpOverlapped=NULL, so every transfer is synchronous like EasyCon. */
        handle = CreateFileW(detail->DevicePath, GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                             FILE_FLAG_OVERLAPPED, NULL);
        if (handle == INVALID_HANDLE_VALUE) {
            last_err = GetLastError();
            if (ctx->verbose) {
                printf("  matched STM32 DFU path but CreateFileW failed (err=%lu): ",
                       (unsigned long)last_err);
                print_wpath(detail->DevicePath);
                printf("\n");
            }
            free(detail);
            continue;
        }

        if (!WinUsb_Initialize(handle, &iface)) {
            last_err = GetLastError();
            if (ctx->verbose) {
                printf("  matched STM32 DFU path but WinUsb_Initialize failed (err=%lu): ",
                       (unsigned long)last_err);
                print_wpath(detail->DevicePath);
                printf("\n");
            }
            CloseHandle(handle);
            free(detail);
            continue;
        }

        ZeroMemory(&desc, sizeof(desc));
        if (!WinUsb_GetDescriptor(iface, USB_DEVICE_DESCRIPTOR_TYPE, 0, 0,
                                  (PUCHAR)&desc, sizeof(desc), &got) ||
            got < sizeof(desc) || desc.idVendor != ST_VID || desc.idProduct != ST_PID) {
            if (ctx->verbose)
                printf("  WinUsb_GetDescriptor did not confirm VID_0483/PID_DF11\n");
            WinUsb_Free(iface);
            CloseHandle(handle);
            free(detail);
            continue;
        }

        if (!WinUsb_SetCurrentAlternateSetting(iface, 0)) {
            printf("warning: WinUsb_SetCurrentAlternateSetting(0) failed (err=%lu), continuing\n",
                   (unsigned long)GetLastError());
        }

        printf("Found STM32 DFU device: VID=%04X PID=%04X bcdDevice=%04X\n",
               desc.idVendor, desc.idProduct, desc.bcdDevice);
        printf("Path: ");
        print_wpath(detail->DevicePath);
        printf("\n");

        ctx->device_handle = handle;
        ctx->iface = iface;
        ctx->opened = 1;
        free(detail);
        SetupDiDestroyDeviceInfoList(set);
        return 1;
    }

    SetupDiDestroyDeviceInfoList(set);

    if (matched == 0) {
        printf("No STM32 ROM DFU device (USB\\VID_0483&PID_DF11) is currently connected.\n");
        printf("Put the board into ROM DFU mode (BOOT0=1 + reset, or hold DFU button while resetting).\n");
    } else {
        printf("Found %u USB path(s) for VID_0483&PID_DF11, but none could be opened as WinUSB (last error %lu).\n",
               matched, (unsigned long)last_err);
        printf("Last path: ");
        print_wpath(last_path);
        printf("\n");
        if (last_err == ERROR_INVALID_HANDLE)
            printf("WinUsb_Initialize error 6 (ERROR_INVALID_HANDLE): the matched interface is not bound to WinUSB.\n");
        printf("Check Device Manager: 'STM32 Bootloader' should be present without a warning icon.\n");
    }
    return 0;
}

static uint8_t *read_file(const WCHAR *path, size_t *out_len)
{
    HANDLE file;
    LARGE_INTEGER size;
    uint8_t *buf;
    DWORD got = 0;

    file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                       FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "cannot open firmware file: ");
        print_winerr("CreateFileW", GetLastError());
        return NULL;
    }
    if (!GetFileSizeEx(file, &size)) {
        print_winerr("GetFileSizeEx", GetLastError());
        CloseHandle(file);
        return NULL;
    }
    if (size.QuadPart <= 0 || size.QuadPart > MAX_FIRMWARE_SIZE) {
        fprintf(stderr, "firmware size %lld is outside 1..%u bytes (512 KiB flash)\n",
                (long long)size.QuadPart, MAX_FIRMWARE_SIZE);
        CloseHandle(file);
        return NULL;
    }

    buf = (uint8_t *)malloc((size_t)size.QuadPart);
    if (!buf) {
        fprintf(stderr, "out of memory\n");
        CloseHandle(file);
        return NULL;
    }
    if (!ReadFile(file, buf, (DWORD)size.QuadPart, &got, NULL) ||
        got != (DWORD)size.QuadPart) {
        print_winerr("ReadFile", GetLastError());
        free(buf);
        CloseHandle(file);
        return NULL;
    }
    CloseHandle(file);
    *out_len = (size_t)size.QuadPart;
    return buf;
}

static uint32_t load_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static int flash_write(dfu_ctx *ctx, const uint8_t *fw, size_t size)
{
    size_t offset = 0;
    unsigned block = 0;
    unsigned total_blocks = (unsigned)((size + CHUNK_SIZE - 1) / CHUNK_SIZE);

    while (offset < size) {
        size_t chunk = size - offset;
        uint32_t addr = FLASH_BASE + (uint32_t)offset;
        if (chunk > CHUNK_SIZE)
            chunk = CHUNK_SIZE;

        block++;
        if (ctx->verbose) {
            printf("Block %u/%u: SET_ADDRESS 0x%08X, DNLOAD wValue=2 len=%u\n",
                   block, total_blocks, addr, (unsigned)chunk);
        } else {
            printf("\rDownloading %u/%u blocks (%u%%)", block - 1, total_blocks,
                   (unsigned)((offset * 100) / size));
            fflush(stdout);
        }

        if (!set_address(ctx, addr)) {
            fprintf(stderr, "\nblock %u: SET_ADDRESS failed\n", block);
            return 0;
        }
        if (!dfu_dnload(ctx, 2, fw + offset, (uint16_t)chunk)) {
            fprintf(stderr, "\nblock %u: data DNLOAD failed at offset 0x%zX len=%u\n",
                    block, offset, (unsigned)chunk);
            return 0;
        }
        if (!poll_complete(ctx, "DNLOAD data", 30)) {
            fprintf(stderr, "block %u: data poll failed at offset 0x%zX\n", block, offset);
            return 0;
        }
        offset += chunk;
    }
    if (!ctx->verbose) {
        printf("\rDownloading %u/%u blocks (100%%)\n", total_blocks, total_blocks);
        fflush(stdout);
    }
    return 1;
}

static int verify_readback(dfu_ctx *ctx, const uint8_t *fw, size_t size)
{
    uint8_t *buf;
    size_t offset = 0;
    uint16_t transaction = 2;
    int ok = 1;

    if (!ensure_idle(ctx))
        return 0;
    if (!set_address(ctx, FLASH_BASE))
        return 0;
    if (!dfu_abort(ctx)) {
        fprintf(stderr, "verify: ABORT before UPLOAD failed\n");
        return 0;
    }
    {
        dfu_status st;
        if (!dfu_get_status(ctx, &st)) {
            fprintf(stderr, "verify: GETSTATUS after ABORT failed\n");
            return 0;
        }
        if (st.bState != DFU_STATE_IDLE) {
            if (!ensure_idle(ctx)) {
                fprintf(stderr, "verify: could not reach dfuIDLE before UPLOAD\n");
                return 0;
            }
        }
    }

    buf = (uint8_t *)malloc(CHUNK_SIZE);
    if (!buf) {
        fprintf(stderr, "out of memory\n");
        return 0;
    }

    while (offset < size) {
        size_t chunk = size - offset;
        ULONG got = 0;
        size_t compare_len;

        if (chunk > CHUNK_SIZE)
            chunk = CHUNK_SIZE;
        if (!dfu_upload(ctx, transaction, buf, (uint16_t)chunk, &got)) {
            fprintf(stderr, "verify: UPLOAD failed at offset 0x%zX len=%u\n",
                    offset, (unsigned)chunk);
            ok = 0;
            break;
        }
        if (got == 0) {
            fprintf(stderr, "verify: UPLOAD returned 0 bytes at offset 0x%zX\n", offset);
            ok = 0;
            break;
        }
        if (got > chunk)
            got = (ULONG)chunk;
        compare_len = (size_t)got;
        if (memcmp(buf, fw + offset, compare_len) != 0) {
            size_t i;
            for (i = 0; i < compare_len; i++) {
                if (buf[i] != fw[offset + i])
                    break;
            }
            fprintf(stderr,
                    "verify: mismatch at offset 0x%zX (flash 0x%02X, expected 0x%02X)\n",
                    offset + i, buf[i], fw[offset + i]);
            ok = 0;
            break;
        }
        offset += compare_len;
        transaction++;
    }

    free(buf);
    if (ok && offset == size)
        printf("Verify: readback matches %zu bytes\n", size);
    else if (ok)
        fprintf(stderr, "verify: uploaded only %zu of %zu bytes\n", offset, size), ok = 0;
    return ok;
}

static void usage(void)
{
    printf(
        "Usage: winusb_flasher.exe [options] [firmware.bin]\n"
        "\n"
        "Options:\n"
        "  -f, --firmware PATH   raw firmware .bin (default: firmware.bin)\n"
        "      --erase-all       use mass erase instead of erasing only the sectors the image touches\n"
        "      --no-verify       skip UPLOAD readback verification\n"
        "      --no-start        do not send the final zero-length DNLOAD wValue=0\n"
        "      --probe           only open the device and print GETSTATUS, then exit\n"
        "  -v, --verbose         print every GETSTATUS and every command\n"
        "  -h, --help            show this help\n"
        "\n"
        "Default erase covers every STM32F411 sector touched by the image; for images\n"
        "<= 64 KiB this matches EasyCon (pages 0x08000000/4000/8000/C000).\n"
        "Replica timing: synchronous WinUSB control transfers, max 2048-byte blocks,\n"
        "GETSTATUS polling accepts states 2/5/6/7 and sleeps max(bwPollTimeout,1) ms.\n");
}

int wmain(int argc, wchar_t **argv)
{
    const WCHAR *fw_path = L"firmware.bin";
    int erase_all = 0;
    int no_verify = 0;
    int no_start = 0;
    int probe_only = 0;
    int verbose = 0;
    uint8_t *fw = NULL;
    size_t fw_size = 0;
    dfu_ctx ctx;
    int rc = 1;
    int i;

    for (i = 1; i < argc; i++) {
        if (!wcscmp(argv[i], L"-h") || !wcscmp(argv[i], L"--help")) {
            usage();
            return 0;
        } else if (!wcscmp(argv[i], L"-f") || !wcscmp(argv[i], L"--firmware")) {
            if (++i >= argc) {
                fprintf(stderr, "error: %s needs a path\n", "firmware option");
                return 1;
            }
            fw_path = argv[i];
        } else if (!wcscmp(argv[i], L"--erase-all")) {
            erase_all = 1;
        } else if (!wcscmp(argv[i], L"--no-verify")) {
            no_verify = 1;
        } else if (!wcscmp(argv[i], L"--no-start")) {
            no_start = 1;
        } else if (!wcscmp(argv[i], L"--probe")) {
            probe_only = 1;
        } else if (!wcscmp(argv[i], L"-v") || !wcscmp(argv[i], L"--verbose")) {
            verbose = 1;
        } else if (argv[i][0] == L'-') {
            fprintf(stderr, "error: unknown option\n");
            usage();
            return 1;
        } else {
            fw_path = argv[i];
        }
    }

    fw = read_file(fw_path, &fw_size);
    if (!fw)
        return 1;

    printf("Firmware: ");
    print_wpath(fw_path);
    printf("\nSize    : %zu bytes\n", fw_size);
    if (fw_size >= 8) {
        printf("Vector  : SP=0x%08X Reset=0x%08X\n",
               load_le32(fw), load_le32(fw + 4));
    }
    printf("Flash   : 0x%08X .. 0x%08X\n", FLASH_BASE, FLASH_BASE + (uint32_t)fw_size - 1);

    ZeroMemory(&ctx, sizeof(ctx));
    ctx.verbose = verbose;
    ctx.device_handle = INVALID_HANDLE_VALUE;

    if (!find_and_open_device(&ctx)) {
        fprintf(stderr,
                "\nCannot open the STM32 DFU device (0483:df11).\n"
                "Make sure the board is in ROM DFU mode and the STM32 Bootloader\n"
                "WinUSB driver is installed, then retry.\n");
        rc = 2;
        goto cleanup;
    }

    if (probe_only) {
        dfu_status st;
        if (!dfu_get_status(&ctx, &st)) {
            fprintf(stderr, "probe: GETSTATUS failed\n");
            goto cleanup;
        }
        printf("Probe: bStatus=%u bwPollTimeout=%ums bState=%u iString=%u\n",
               st.bStatus, (unsigned)st.bwPollTimeout, st.bState, st.iString);
        rc = 0;
        goto cleanup;
    }

    printf("Entering dfuIDLE...\n");
    if (!ensure_idle(&ctx)) {
        fprintf(stderr, "failed to enter dfuIDLE\n");
        goto cleanup;
    }

    if (erase_all) {
        printf("Erasing: mass erase...\n");
        fflush(stdout);
        if (!special_command(&ctx, "MASS_ERASE", 0x41, 0, 1)) {
            fprintf(stderr, "mass erase failed\n");
            goto cleanup;
        }
        printf("Erase: mass erase complete\n");
    } else {
        uint32_t fw_last = FLASH_BASE + (uint32_t)fw_size - 1u;
        size_t s;
        unsigned erased = 0;

        printf("Erasing: sectors covering 0x%08X..0x%08X...\n", FLASH_BASE, fw_last);
        fflush(stdout);
        for (s = 0; s < F411_SECTOR_COUNT; s++) {
            uint32_t s_start = f411_sectors[s].start;
            uint32_t s_end = s_start + f411_sectors[s].size - 1u;
            if (s_end < FLASH_BASE || s_start > fw_last)
                continue;
            {
                char name[64];
                snprintf(name, sizeof(name), "ERASE_PAGE 0x%08X", s_start);
                if (!special_command(&ctx, name, 0x41, s_start, 0)) {
                    fprintf(stderr, "page erase failed at 0x%08X\n", s_start);
                    goto cleanup;
                }
                erased++;
            }
        }
        printf("Erase: %u sector(s) complete\n", erased);
    }

    if (!flash_write(&ctx, fw, fw_size)) {
        fprintf(stderr, "flash write failed\n");
        goto cleanup;
    }
    printf("Download complete: %zu bytes written\n", fw_size);

    if (!no_verify) {
        if (!verify_readback(&ctx, fw, fw_size)) {
            fprintf(stderr, "readback verification failed\n");
            goto cleanup;
        }
    } else {
        printf("Verify: skipped (--no-verify)\n");
    }

    if (!no_start) {
        dfu_status st;
        printf("Starting firmware: ensure_idle, SET_ADDRESS 0x%08X, zero-length DNLOAD wValue=0...\n",
               FLASH_BASE);
        fflush(stdout);
        if (!ensure_idle(&ctx)) {
            fprintf(stderr, "start: ensure_idle failed\n");
            goto cleanup;
        }
        if (!set_address(&ctx, FLASH_BASE)) {
            fprintf(stderr, "start: SET_ADDRESS failed\n");
            goto cleanup;
        }
        if (!dfu_dnload(&ctx, 0, NULL, 0)) {
            fprintf(stderr, "start: zero-length DNLOAD failed\n");
            goto cleanup;
        }
        if (dfu_get_status(&ctx, &st)) {
            printf("Start: GETSTATUS status=%u state=%u timeout=%ums\n",
                   st.bStatus, st.bState, (unsigned)st.bwPollTimeout);
        } else {
            printf("Start: GETSTATUS failed (device may already have reset, non-fatal)\n");
        }
    } else {
        printf("Start: skipped (--no-start)\n");
    }

    printf("Done.\n");
    rc = 0;

cleanup:
    dfu_close(&ctx);
    free(fw);
    return rc;
}
