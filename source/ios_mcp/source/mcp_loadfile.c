/* Patch for MCP_LoadFile (ioctl 0x53).
 * Also adds a sibling ioctl, 0x64, that allows setting a custom path to a main RPX
 *
 * Reference for most of the types and whatever:
 * https://github.com/exjam/decaf-emu/tree/ios/src/libdecaf/src/ios/mcp
 *
 * This is a proof of concept, and shouldn't be used until it's cleaned up a bit.
 * Co-authored by exjam, Maschell and QuarkTheAwesome
 *
 * Flow of calls:
 * - kernel loads system libraries, app rpx or user calls OSDynLoad
 * - goes to loader.elf, which will call ioctl 0x53
 *   - with fileType = LOAD_FILE_CAFE_OS
 *   - on failure, again with LOAD_FILE_PROCESS_CODE
 *   - on failure, again with LOAD_FILE_SYS_DATA_CODE
 * - each request routes here where we can do whatever
 */

#include "../../common/ipc_defs.h"
#include "../../common/kernel_commands.h"
#include "fsa.h"
#include "imports.h"
#include "ipc_types.h"
#include "logger.h"
#include "svc.h"
#include "syslogserver.h"
#include <inttypes.h>

#include <mocha/commands.h>
#include <stdio.h>
#include <string.h>
#include <sys/unistd.h>
#include <unistd.h>

typedef enum {
    MOCHA_LOAD_TARGET_DEVICE_NONE = 0,
    MOCHA_LOAD_TARGET_DEVICE_SD   = 1,
    MOCHA_LOAD_TARGET_DEVICE_MLC  = 2,
} LoadTargetDevice;

static int
MCP_LoadCustomFile(LoadTargetDevice target, char *path, uint32_t filesize, uint32_t fileoffset, void *buffer_out,
                   uint32_t buffer_len,
                   uint32_t pos, bool isRPX);

int (*const real_MCP_LoadFile)(ipcmessage *msg) = (int (*)(ipcmessage *))(0x0501CAA8 + 1); //+1 for thumb
int (*const MCP_DoLoadFile)(const char *path,
                            const char *path2,
                            void *outputBuffer,
                            uint32_t outLength,
                            uint32_t pos,
                            int *bytesRead,
                            uint32_t unk)       = (int (*)(const char *,
                                                     const char *,
                                                     void *,
                                                     uint32_t,
                                                     uint32_t,
                                                     int *,
                                                     uint32_t))(0x05017248 + 1);

typedef enum {
    REPLACEMENT_TYPE_INVALID                              = 0,
    REPLACEMENT_TYPE_HOMEBREW_RPX                         = 1,
    REPLACEMENT_TYPE_HOMEBREW_RPL                         = 2,
    REPLACEMENT_TYPE_BY_PATH                              = 3,
    REPLACEMENT_TYPE_UNTIL_MEM_HOOK_COMPLETED_BUT_BY_PATH = 4,
    // WiiU USB Loader: serve the host's main RPX (safe.rpx) and every process .rpl from a game's code dir on the SD card.
    // replacementPath = code dir relative to SD root, replaceName = the game's .rpx file name.
    REPLACEMENT_TYPE_USBLDR_GAME_CODE_DIR = 5,
} ReplacementType;

// WiiU USB Loader IPC command (ioctl 100). Payload after the command word: USBLDRCodeDirInfo.
#define IPC_CUSTOM_USBLDR_SET_CODE_DIR 0xE0
typedef struct __attribute((packed)) {
    char codeDir[256]; // relative to SD root, e.g. "wiiu/usbloader/cache/AKBE01/code"
    char rpxName[64];  // e.g. "Kinopio.rpx"
} USBLDRCodeDirInfo;

// Optional, right after USBLDRCodeDirInfo: the game's own cos.xml memory values. Without them the host gets the
// homebrew boost (32 MiB codegen, 64 MiB code), which left Donkey Kong and Mario Kart 8 short of memory (phase 5).
#define USBLDR_COS_MAGIC 0x434F5331 // "COS1"
typedef struct __attribute((packed)) {
    uint32_t magic;
    uint32_t max_size, avail_size, codegen_size, codegen_core, max_codesize, overlay_arena;
    uint32_t num_workarea_heap_blocks, num_codearea_heap_blocks;
    uint32_t default_stack_size[3], default_redzone_size[3], exception_stack_size[3];
    uint32_t sdk_version; // from the game's app.xml: coreinit picks per-SDK behaviour (e.g. thread blocking at exit) from it
} USBLDRCosValues;

// WiiU USB Loader IPC command (ioctl 100): where the game's code files lie on the USB drive, so they are read straight
// from it (FAT32, which IOSU can't mount there) instead of from a copy on the SD card. Sent before
// IPC_CUSTOM_USBLDR_SET_CODE_DIR. Reply: USBLDR_MAP_MAGIC, then a checksum per file of the first sector of each of its
// extents and its last sector, which the app compares with its own reads before it relies on the map.
#define IPC_CUSTOM_USBLDR_SET_CODE_MAP 0xE1
#define USBLDR_MAP_MAGIC   0x4D415031 // "MAP1"
#define USBLDR_MAP_CODEDIR "@usb"     // as codeDir: use the map instead of a folder on the SD card
typedef struct __attribute((packed)) {
    uint32_t magic, sectorSize, fileCount, extentCount;
    char device[16]; // "/dev/usb01"
} USBLDRMapHeader; // then fileCount USBLDRMapFile, then extentCount USBLDRMapExtent
typedef struct __attribute((packed)) {
    char name[64];
    uint32_t size, firstExtent, extentCount;
} USBLDRMapFile;
typedef struct __attribute((packed)) {
    uint32_t fileOffset, sector, sectors; // fileOffset in bytes, sector from the start of the drive
} USBLDRMapExtent;

static USBLDRMapHeader *gUsbldrMap = NULL;

static USBLDRCosValues gUsbldrCos;
static bool gUsbldrCosValid = false;

typedef enum {
    REPLACEMENT_LIFETIME_INVALID                = 0,
    REPLACEMENT_LIFETIME_UNLIMITED              = 1,
    REPLACEMENT_LIFETIME_ONE_RPX_LAUNCH         = 2,
    REPLACEMENT_LIFETIME_DURING_RPX_REPLACEMENT = 3,
} ReplacementLifetime;

typedef enum {
    PATH_RELATIVE_INVALID        = 0,
    PATH_RELATIVE_TO_ENVIRONMENT = 1,
    PATH_RELATIVE_TO_SD_ROOT     = 2,
    PATH_RELATIVE_TO_MLC_ROOT    = 3,
} PathRelativeTo;


typedef struct RPXFileReplacements {
    ReplacementType type;
    ReplacementLifetime lifetime;
    char replaceName[0x40];
    char replacementPath[256];
    PathRelativeTo relativeTo;
    uint32_t fileSize;
    uint32_t fileOffset;
    uint32_t ageInApplicationStarts;
} RPXFileReplacements;

static bool gMemHookCompleted = false;
static bool sReplacedLastRPX  = false;


// Dynamic replacements have priority over default replacements
static RPXFileReplacements *gDynamicReplacements[5] = {};

static const RPXFileReplacements gDefaultReplacements[] = {
        // Redirect men.rpx [ENVIRONMENT]/root.rpx until IPC_CUSTOM_MEN_RPX_HOOK_COMPLETED has been called. (e.g. to init PPC homebrew after iosu-reload)
        {REPLACEMENT_TYPE_UNTIL_MEM_HOOK_COMPLETED_BUT_BY_PATH, REPLACEMENT_LIFETIME_UNLIMITED, "men.rpx", "root.rpx", PATH_RELATIVE_TO_ENVIRONMENT, 0, 0, 0},
        {REPLACEMENT_TYPE_UNTIL_MEM_HOOK_COMPLETED_BUT_BY_PATH, REPLACEMENT_LIFETIME_UNLIMITED, "WAGONU.rpx", "root.rpx", PATH_RELATIVE_TO_ENVIRONMENT, 0, 0, 0},
        // Redirect men.rpx to [ENVIRONMENT]/men.rpx
        {REPLACEMENT_TYPE_BY_PATH, REPLACEMENT_LIFETIME_UNLIMITED, "men.rpx", "men.rpx", PATH_RELATIVE_TO_ENVIRONMENT, 0, 0, 0},
        // Try to load the real H&S safe.rpx from backup
        {REPLACEMENT_TYPE_BY_PATH, REPLACEMENT_LIFETIME_UNLIMITED, "safe.rpx", "sys/title/00050010/1004e000/content/safe.rpx.bak", PATH_RELATIVE_TO_MLC_ROOT, 0, 0, 0},
        {REPLACEMENT_TYPE_BY_PATH, REPLACEMENT_LIFETIME_UNLIMITED, "safe.rpx", "sys/title/00050010/1004e100/content/safe.rpx.bak", PATH_RELATIVE_TO_MLC_ROOT, 0, 0, 0},
        {REPLACEMENT_TYPE_BY_PATH, REPLACEMENT_LIFETIME_UNLIMITED, "safe.rpx", "sys/title/00050010/1004e200/content/safe.rpx.bak", PATH_RELATIVE_TO_MLC_ROOT, 0, 0, 0},
};


// should be at least the size of gDefaultReplacements and gDynamicReplacements
#define TEMP_ARRAY_SIZE 11

bool addDynamicReplacement(RPXFileReplacements *pReplacements) {
    for (uint32_t i = 0; i < sizeof(gDynamicReplacements) / sizeof(gDynamicReplacements[0]); i++) {
        if (gDynamicReplacements[i] == NULL) {
            gDynamicReplacements[i] = pReplacements;
            return true;
        }
    }
    DEBUG_FUNCTION_LINE("Failed to find empty slot!\n");
    return false;
}

void RemoveByLifetime(ReplacementLifetime lifetime) {
    for (uint32_t i = 0; i < sizeof(gDynamicReplacements) / sizeof(gDynamicReplacements[0]); i++) {
        if (gDynamicReplacements[i] != NULL && gDynamicReplacements[i]->lifetime == lifetime) {
            // We DON'T want to remove new entries which had the chance to be used
            // There are intended to be used for the NEXT application start.
            if (lifetime == REPLACEMENT_LIFETIME_DURING_RPX_REPLACEMENT &&
                gDynamicReplacements[i]->ageInApplicationStarts == 0) {
                continue;
            }
            /*DEBUG_FUNCTION_LINE("Remove item %p: lifetime: %d type: %d replace: %s replaceWith: %s\n",
                                gDynamicReplacements[i], gDynamicReplacements[i]->lifetime,
                                gDynamicReplacements[i]->type, gDynamicReplacements[i]->replaceName,
                                gDynamicReplacements[i]->replacementPath);*/
            svcFree(0xCAFF, gDynamicReplacements[i]);
            gDynamicReplacements[i] = NULL;
        }
    }
}

static inline int EndsWith(const char *str, const char *suffix) {
    if (!str || !suffix)
        return 0;
    size_t lenstr    = strlen(str);
    size_t lensuffix = strlen(suffix);
    if (lensuffix > lenstr)
        return 0;
    return strncmp(str + lenstr - lensuffix, suffix, lensuffix) == 0;
}

// Set filesize to 0 if unknown.
static int
MCP_LoadCustomFile(LoadTargetDevice target, char *path, uint32_t filesize, uint32_t fileoffset, void *buffer_out,
                   uint32_t buffer_len,
                   uint32_t pos, bool isRPX) {
    if (path == NULL || (filesize > 0 && (pos > filesize))) {
        return 0;
    }

    char filepath[256];
    memset(filepath, 0, sizeof(filepath));
    strncpy(filepath, path, sizeof(filepath) - 1);

    char mountpath[] = "/vol/storage_iosu_homebrew";

    if (target == MOCHA_LOAD_TARGET_DEVICE_SD) {
        int fsa_h = svcOpen("/dev/fsa", 0);
        FSA_Mount(fsa_h, "/dev/sdcard01", mountpath, 2, NULL, 0);
        svcClose(fsa_h);

        strncpy(filepath, mountpath, sizeof(filepath) - 1);
        strncat(filepath, "/", (sizeof(filepath) - 1) - strlen(filepath));
        strncat(filepath, path, (sizeof(filepath) - 1) - strlen(filepath));
    }

    DEBUG_FUNCTION_LINE("Trying to load .rpx from custom path \"%s\"\n", filepath);

    int bytesRead = 0;
    int result    = MCP_DoLoadFile(filepath, NULL, buffer_out, buffer_len, pos + fileoffset, &bytesRead, 0);
    DEBUG_FUNCTION_LINE("MCP_DoLoadFile returned %d, bytesRead = %d pos %lu\n", result, bytesRead, pos + fileoffset);

    if (result >= 0) {
        if (bytesRead <= 0) {
            result = 0;
        } else {
            if (filesize > 0 && (bytesRead + pos > filesize)) {
                result = filesize - pos;
            } else {
                result = bytesRead;
            }
        }
    }

    // Unmount the sd card once the whole file has been read or there was an error
    if ((result >= 0 && result < 0x400000) || result < 0) {
        if (target == MOCHA_LOAD_TARGET_DEVICE_SD) {
            int fsa_h = svcOpen("/dev/fsa", 0);
            FSA_Unmount(fsa_h, mountpath, 0x80000002);
            svcClose(fsa_h);
        }
        if (isRPX) {
            // if we have read less than 0x400000 bytes we have read the whole file.
            // We can now remove the replacements with "one launch" lifetime
            RemoveByLifetime(REPLACEMENT_LIFETIME_ONE_RPX_LAUNCH);
        }
    }

    return result;
}

static void usbldrMapFree() {
    if (gUsbldrMap) svcFree(0xCAFF, gUsbldrMap);
    gUsbldrMap = NULL;
}

static inline char lowerCase(char c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

// FAT32 names don't distinguish upper and lower case.
static const USBLDRMapFile *usbldrMapFind(const char *name) {
    const USBLDRMapFile *f = (const USBLDRMapFile *) (gUsbldrMap + 1);
    for (uint32_t i = 0; i < gUsbldrMap->fileCount; i++) {
        uint32_t k = 0;
        while (k < sizeof(f[i].name) && f[i].name[k] && lowerCase(f[i].name[k]) == lowerCase(name[k])) k++;
        if (k < sizeof(f[i].name) && f[i].name[k] == 0 && name[k] == 0) return &f[i];
    }
    return NULL;
}

// Reads up to len bytes at pos (a multiple of the sector size; len too) with the drive already open. Whole sectors are
// read, so bytes after the end of the file may be written to out, never past len. Returns the bytes of the file read.
static int usbldrMapRead(int fsa, int dev, const USBLDRMapFile *f, uint32_t pos, uint8_t *out, uint32_t len) {
    const USBLDRMapExtent *e = (const USBLDRMapExtent *) ((const USBLDRMapFile *) (gUsbldrMap + 1) + gUsbldrMap->fileCount) + f->firstExtent;
    uint32_t ss              = gUsbldrMap->sectorSize;
    if (pos >= f->size) return 0;
    if ((pos | len) & (ss - 1)) return -1;
    uint32_t want = f->size - pos < len ? f->size - pos : len;
    uint32_t i    = 0;
    for (uint32_t done = 0; done < want;) {
        uint32_t sector = (pos + done) / ss;
        while (i < f->extentCount && sector >= e[i].fileOffset / ss + e[i].sectors) i++;
        if (i == f->extentCount || sector < e[i].fileOffset / ss) return -1;
        uint32_t skip  = sector - e[i].fileOffset / ss;
        uint32_t count = (want - done + ss - 1) / ss;
        if (count > e[i].sectors - skip) count = e[i].sectors - skip;
        if (count > 0x100000 / ss) count = 0x100000 / ss; // 1 MiB per USB request, like the app and plugin
        int res = FSA_RawRead(fsa, out + done, ss, count, e[i].sector + skip, dev);
        if (res < 0) return res;
        done += count * ss;
    }
    return (int) want;
}

static int usbldrMapOpen(int *fsa) {
    int dev = -1;
    *fsa    = svcOpen("/dev/fsa", 0);
    if (*fsa < 0) return -1;
    if (FSA_RawOpen(*fsa, gUsbldrMap->device, &dev) < 0 || dev < 0) {
        svcClose(*fsa);
        return -1;
    }
    return dev;
}

static void usbldrMapClose(int fsa, int dev) {
    FSA_RawClose(fsa, dev);
    svcClose(fsa);
}

static uint32_t fnv(uint32_t h, const uint8_t *p, int n) {
    while (n-- > 0) h = (h ^ *p++) * 0x01000193;
    return h;
}

// Takes over the map in the request, checks it and fills in the reply.
static int usbldrMapSet(ipcmessage *msg) {
    usbldrMapFree();
    uint32_t len = msg->ioctl.length_in - 4;
    if (msg->ioctl.length_in < 4 + sizeof(USBLDRMapHeader) || len > 0x4000) return 29;
    USBLDRMapHeader *h = svcAllocAlign(0xCAFF, len, 0x40);
    if (!h) return 22;
    memcpy(h, &msg->ioctl.buffer_in[1], len);
    gUsbldrMap = h;
    int res    = 29;
    // Counts are checked one by one first, so the size sum can't overflow.
    if (h->magic != USBLDR_MAP_MAGIC || (h->sectorSize != 512 && h->sectorSize != 1024 && h->sectorSize != 2048 && h->sectorSize != 4096) ||
        h->fileCount == 0 || h->fileCount > 0x100 || h->extentCount > 0x1000 ||
        sizeof(*h) + h->fileCount * sizeof(USBLDRMapFile) + h->extentCount * sizeof(USBLDRMapExtent) > len ||
        !msg->ioctl.buffer_io || msg->ioctl.length_io < 4 + 4 * h->fileCount) {
        usbldrMapFree();
        return res;
    }
    h->device[sizeof(h->device) - 1] = 0;
    const USBLDRMapFile *f           = (const USBLDRMapFile *) (h + 1);
    const USBLDRMapExtent *e         = (const USBLDRMapExtent *) (f + h->fileCount);

    int fsa = -1, dev = -1;
    uint32_t ss  = h->sectorSize;
    uint8_t *buf = svcAllocAlign(0xCAFF, 0x1000, 0x40);
    res          = 22;
    if (!buf || (dev = usbldrMapOpen(&fsa)) < 0) goto out;
    for (uint32_t i = 0; i < h->fileCount; i++) {
        if (f[i].size == 0 || f[i].extentCount > h->extentCount || f[i].firstExtent > h->extentCount - f[i].extentCount) goto out;
        uint32_t sum = 0x811C9DC5;
        for (uint32_t k = 0; k <= f[i].extentCount; k++) {
            uint32_t pos = k < f[i].extentCount ? e[f[i].firstExtent + k].fileOffset : (f[i].size - 1) / ss * ss;
            int n        = usbldrMapRead(fsa, dev, &f[i], pos, buf, ss);
            if (n <= 0) goto out;
            sum = fnv(sum, buf, n);
        }
        msg->ioctl.buffer_io[1 + i] = sum;
    }
    msg->ioctl.buffer_io[0] = USBLDR_MAP_MAGIC;
    res                     = 0;
out:
    if (dev >= 0) usbldrMapClose(fsa, dev);
    if (buf) svcFree(0xCAFF, buf);
    DEBUG_FUNCTION_LINE("[usbloadiine] code map: %lu files, %s, result %d\n", h->fileCount, h->device, res);
    if (res != 0) usbldrMapFree();
    return res;
}

// One MCP_LoadFile request of a file in the map. Not in the map or an error: < 0, as if the file didn't exist.
static int usbldrMapLoad(ipcmessage *msg, const char *name, uint32_t pos, bool isRPX) {
    const USBLDRMapFile *f = gUsbldrMap ? usbldrMapFind(name) : NULL;
    if (!f) return -1;
    if (pos == 0) {
        DEBUG_FUNCTION_LINE("[usbloadiine] %s from the USB drive, %lu bytes\n", name, f->size);
    }
    int fsa, dev = usbldrMapOpen(&fsa);
    int res = -1;
    if (dev >= 0) {
        res = usbldrMapRead(fsa, dev, f, pos, (uint8_t *) msg->ioctl.buffer_io, msg->ioctl.length_io & ~(gUsbldrMap->sectorSize - 1));
        usbldrMapClose(fsa, dev);
    }
    if (res < 0) {
        DEBUG_FUNCTION_LINE("[usbloadiine] reading %s at %lu failed: %d\n", name, pos, res);
    }
    // like MCP_LoadCustomFile: less than 4 MiB means the whole file has been read
    if (isRPX && res < 0x400000) RemoveByLifetime(REPLACEMENT_LIFETIME_ONE_RPX_LAUNCH);
    return res;
}

int DoSDRedirectionByPath(ipcmessage *msg, MCPLoadFileRequest *request) {
    if (strlen(request->name) > 1 && request->name[0] == '~' && request->name[1] == '|') {
        // OSDynload_Acquire is cutting of the name right after the last '/'. This means "~/wiiu/libs/test.rpl" would simply become "test.rpl".
        // To still have directories, Mocha expects '|' instead of '/'. (Modules like the AromaBaseModule might handle this transparent for the user.)
        // Example: "~|wiiu|libs|test.rpl" would load "sd://wiiu/libs/test.rpl".
        char *curPtr = &request->name[1];
        while (*curPtr != '\0') {
            if (*curPtr == '|') {
                *curPtr = '/';
            }
            curPtr++;
        }
        // DEBUG_FUNCTION_LINE("Trying to load %s from sd\n", &request->name[2]);
        int result = MCP_LoadCustomFile(MOCHA_LOAD_TARGET_DEVICE_SD, &request->name[2], 0, 0, msg->ioctl.buffer_io,
                                        msg->ioctl.length_io, request->pos, EndsWith(request->name, ".rpx"));

        if (result >= 0) {
            return result;
        } else {
            DEBUG_FUNCTION_LINE("Failed: result was %d\n", result);
        }
        return real_MCP_LoadFile(msg);
    }
    return -1;
}

bool isCurrentHomebrewWrapperReplacement(MCPLoadFileRequest *request) {
    if ((strncmp("ply.rpx", request->name, strlen("ply.rpx")) == 0) ||
        (strncmp("safe.rpx", request->name, strlen("safe.rpx")) == 0)) {
        return true;
    }
    return false;
}

const RPXFileReplacements *GetCurrentRPXReplacementEx(MCPLoadFileRequest *request, const RPXFileReplacements **list, uint32_t list_size, uint32_t *offset) {
    if (!offset || *offset >= list_size) {
        return NULL;
    }
    for (uint32_t i = *offset; i < list_size; i++) {
        const RPXFileReplacements *cur = list[i];
        if (cur == NULL || cur->lifetime == REPLACEMENT_LIFETIME_INVALID) {
            continue;
        }
        bool valid = false;
        switch (cur->type) {
            case REPLACEMENT_TYPE_HOMEBREW_RPX: {
                // DEBUG_FUNCTION_LINE("Check REPLACEMENT_TYPE_HOMEBREW_RPX for %s... ", cur->replacementPath);
                if (isCurrentHomebrewWrapperReplacement(request)) {
                    // printf("Yay!\n");
                    valid = true;
                } else {
                    // printf("No :(!\n");
                }
                break;
            }
            case REPLACEMENT_TYPE_HOMEBREW_RPL:
                // DEBUG_FUNCTION_LINE("Check REPLACEMENT_TYPE_HOMEBREW_RPL for %s (%s) == %s (sReplacedLastRPX %d)... ", cur->replaceName,
                //                    cur->replacementPath, request->name, sReplacedLastRPX);
                if (sReplacedLastRPX && strncmp(cur->replaceName, request->name, sizeof(request->name) - 1) == 0) {
                    // printf("Yay!\n");
                    valid = true;
                } else {
                    // printf("No :(!\n");
                }
                break;
            case REPLACEMENT_TYPE_BY_PATH:
                // DEBUG_FUNCTION_LINE("Check REPLACEMENT_TYPE_BY_PATH for %s (%s) == %s... ", cur->replaceName,
                //                    cur->replacementPath, request->name);
                if (strncmp(cur->replaceName, request->name, sizeof(request->name) - 1) == 0) {
                    // printf("Yay!\n");
                    valid = true;
                } else {
                    // printf("No :(!\n");
                }
                break;
            case REPLACEMENT_TYPE_UNTIL_MEM_HOOK_COMPLETED_BUT_BY_PATH:
                // DEBUG_FUNCTION_LINE("Check REPLACEMENT_TYPE_UNTIL_MEM_HOOK_COMPLETED_BUT_BY_PATH for %s (%s) == %s... ", cur->replaceName,
                //                    cur->replacementPath, request->name);
                if (strncmp(cur->replaceName, request->name, sizeof(request->name) - 1) == 0 && !gMemHookCompleted) {
                    // printf("Yay!\n");
                    valid = true;
                } else {
                    // printf("No :(!\n");
                }
                break;
            case REPLACEMENT_TYPE_USBLDR_GAME_CODE_DIR:
                // Main RPX: the host's safe.rpx becomes the game's .rpx.
                // Libraries: only once the loader falls back to the process's own code dir (system .rpl files like
                // coreinit.rpl are found earlier as LOAD_FILE_CAFE_OS and never get here).
                if (isCurrentHomebrewWrapperReplacement(request) ||
                    (sReplacedLastRPX && request->type == LOAD_FILE_PROCESS_CODE && EndsWith(request->name, ".rpl"))) {
                    valid = true;
                }
                break;
            case REPLACEMENT_TYPE_INVALID:
                DEBUG_FUNCTION_LINE("REPLACEMENT_TYPE_INVALID\n");
                break;
        }
        if (valid) {
            *offset = i + 1;
            return cur;
        }
    }
    return NULL;
}

static uint32_t getReplacementDataInSingleArray(const RPXFileReplacements **tmpArray, uint32_t tmpArraySize) {
    uint32_t offsetInResult = 0;

    for (uint32_t i = 0; i < sizeof(gDynamicReplacements) / sizeof(gDynamicReplacements[0]); i++) {
        if (offsetInResult >= tmpArraySize) {
            DEBUG_FUNCTION_LINE("ELEMENTS DO NOT FIT INTO ARRAY");
            return offsetInResult;
        }
        if (gDynamicReplacements[i] != NULL) {
            tmpArray[offsetInResult] = gDynamicReplacements[i];
            offsetInResult++;
        }
    }

    for (uint32_t i = 0; i < sizeof(gDefaultReplacements) / sizeof(gDefaultReplacements[0]); i++) {
        if (offsetInResult >= tmpArraySize) {
            DEBUG_FUNCTION_LINE("ELEMENTS DO NOT FIT INTO ARRAY");
            return offsetInResult;
        }
        if (gDefaultReplacements[i].lifetime != REPLACEMENT_LIFETIME_INVALID) {
            tmpArray[offsetInResult] = &gDefaultReplacements[i];
            offsetInResult++;
        }
    }
    return offsetInResult;
}

const RPXFileReplacements *GetCurrentRPXReplacement(MCPLoadFileRequest *request, uint32_t *offset) {
    const RPXFileReplacements *tmpArray[TEMP_ARRAY_SIZE] = {};
    uint32_t elementsInArray                             = getReplacementDataInSingleArray(tmpArray, TEMP_ARRAY_SIZE);
    if (elementsInArray == 0) {
        return NULL;
    }

    return GetCurrentRPXReplacementEx(request, tmpArray, elementsInArray, offset);
}

int DoReplacementByStruct(ipcmessage *msg, MCPLoadFileRequest *request, const RPXFileReplacements *curReplacement) {
    char _rpxpath[256] = {};

    LoadTargetDevice target = MOCHA_LOAD_TARGET_DEVICE_NONE;
    if (curReplacement->type == REPLACEMENT_TYPE_USBLDR_GAME_CODE_DIR) {
        const char *file = isCurrentHomebrewWrapperReplacement(request) ? curReplacement->replaceName : request->name;
        if (strncmp(curReplacement->replacementPath, USBLDR_MAP_CODEDIR, sizeof(USBLDR_MAP_CODEDIR)) == 0) {
            return usbldrMapLoad(msg, file, request->pos, EndsWith(request->name, ".rpx"));
        }
        snprintf(_rpxpath, sizeof(_rpxpath) - 1, "%s/%s", curReplacement->replacementPath, file);
        if (request->pos == 0) {
            DEBUG_FUNCTION_LINE("[usbloadiine] %s -> sd:/%s\n", request->name, _rpxpath);
        }
        return MCP_LoadCustomFile(MOCHA_LOAD_TARGET_DEVICE_SD, _rpxpath, 0, 0, msg->ioctl.buffer_io, msg->ioctl.length_io,
                                  request->pos, EndsWith(request->name, ".rpx"));
    }
    if (curReplacement->relativeTo == PATH_RELATIVE_TO_ENVIRONMENT) {
        char *environmentPath = &((char *) 0x0511FF00)[19];
        snprintf(_rpxpath, sizeof(_rpxpath) - 1, "%s/%s", environmentPath, curReplacement->replacementPath); // Copy in environment path
        target = MOCHA_LOAD_TARGET_DEVICE_SD;
    } else if (curReplacement->relativeTo == PATH_RELATIVE_TO_SD_ROOT) {
        strncpy(_rpxpath, curReplacement->replacementPath, sizeof(_rpxpath) - 1);
        target = MOCHA_LOAD_TARGET_DEVICE_SD;
    } else if (curReplacement->relativeTo == PATH_RELATIVE_TO_MLC_ROOT) {
        strncpy(_rpxpath, curReplacement->replacementPath, sizeof(_rpxpath) - 1);
        snprintf(_rpxpath, sizeof(_rpxpath) - 1, "/vol/storage_mlc01/%s", curReplacement->replacementPath); // Copy in environment path
        target = MOCHA_LOAD_TARGET_DEVICE_MLC;
    } else {
        DEBUG_FUNCTION_LINE("Unknown relativeTo: %d\n", curReplacement->relativeTo);
        return -1;
    }

    // DEBUG_FUNCTION_LINE("Load custom file %s\n", _rpxpath);
    return MCP_LoadCustomFile(target,
                              _rpxpath,
                              curReplacement->fileSize,
                              curReplacement->fileOffset,
                              msg->ioctl.buffer_io,
                              msg->ioctl.length_io,
                              request->pos, EndsWith(request->name, ".rpx"));
}

int MCPLoadFileReplacement(ipcmessage *msg, MCPLoadFileRequest *request) {
    int res;

    if ((res = DoSDRedirectionByPath(msg, request)) >= 0) {
        // DEBUG_FUNCTION_LINE("We replaced by path!\n");
        return res;
    }

    // Try any fitting rpx replacement
    uint32_t offset                           = 0;
    const RPXFileReplacements *curReplacement = NULL;
    do {
        // the offset is used as input AND output.
        // The start index for looking for a replacement will be read from "offset"
        // if the function returns != NULL, offset will be set to the next possible index/offset
        curReplacement = GetCurrentRPXReplacement(request, &offset);
        if (curReplacement == NULL) {
            // DEBUG_FUNCTION_LINE("Couldn't find replacement for %s!\n", request->name);
            return -1;
        }

        if ((res = DoReplacementByStruct(msg, request, curReplacement)) >= 0) {
            return res;
        }
    } while (curReplacement);

    return -1;
}

void IncreaseApplicationStartCounter() {
    for (uint32_t i = 0; i < sizeof(gDynamicReplacements) / sizeof(gDynamicReplacements[0]); i++) {
        if (gDynamicReplacements[i] != NULL) {
            gDynamicReplacements[i]->ageInApplicationStarts++;
        }
    }
}

bool hasHomebrewReplacementsEx(const RPXFileReplacements **list, uint32_t list_size) {
    for (uint32_t i = 0; i < list_size; i++) {
        const RPXFileReplacements *cur = list[i];
        if (cur != NULL && cur->type != REPLACEMENT_TYPE_INVALID) {
            // A WiiU USB Loader game also runs in the H&S host and needs the same memory/codegen boost.
            if (cur->type == REPLACEMENT_TYPE_HOMEBREW_RPX || cur->type == REPLACEMENT_TYPE_USBLDR_GAME_CODE_DIR) {
                return true;
            }
        }
    }
    return false;
}

static bool hasUsbldrGameReplacement() {
    const RPXFileReplacements *tmpArray[TEMP_ARRAY_SIZE] = {};
    uint32_t n                                           = getReplacementDataInSingleArray(tmpArray, TEMP_ARRAY_SIZE);
    for (uint32_t i = 0; i < n; i++) {
        if (tmpArray[i] && tmpArray[i]->type == REPLACEMENT_TYPE_USBLDR_GAME_CODE_DIR) return true;
    }
    return false;
}

bool hasHomebrewReplacements() {
    const RPXFileReplacements *tmpArray[TEMP_ARRAY_SIZE] = {};
    uint32_t elementsInArray                             = getReplacementDataInSingleArray(tmpArray, TEMP_ARRAY_SIZE);
    if (elementsInArray == 0) {
        return false;
    }

    if (!hasHomebrewReplacementsEx(tmpArray, elementsInArray)) {
        // DEBUG_FUNCTION_LINE("Has no homebrew replacements\n");
        return false;
    }
    return true;
}

int _MCP_LoadFile_patch(ipcmessage *msg) {
    MCPLoadFileRequest *request = (MCPLoadFileRequest *) msg->ioctl.buffer_in;

    // we only care about Foreground app/COS-MASTER for now.
    if (request->cafe_pid != 7) {
        // DEBUG_FUNCTION_LINE("Not for pid 7, lets ignore\n");
        return real_MCP_LoadFile(msg);
    }

    bool requestIsRPX = EndsWith(request->name, ".rpx");

    // Check if a fresh RPX is loaded
    if (request->pos == 0 && requestIsRPX) {
        // DEBUG_FUNCTION_LINE("fresh RPX load\n");
        // Remove any old replacements that should only survive one RPX replacement
        RemoveByLifetime(REPLACEMENT_LIFETIME_DURING_RPX_REPLACEMENT);
        // Increase of the all replacements when we load a new RPX!
        IncreaseApplicationStartCounter();
        sReplacedLastRPX = false;
    }

    int res;
    if ((res = MCPLoadFileReplacement(msg, request)) >= 0) {
        if (requestIsRPX) {
            sReplacedLastRPX = true;
        }
        return res;
    }

    res = real_MCP_LoadFile(msg);
    return res;
}

void _MassEffect3LaunchDetected() {
    DEBUG_FUNCTION_LINE("Start of Mass Effects 3 detected. Do NOT keep aroma loaded on iosu reload\n");
    svcCustomKernelCommand(KERNEL_WRITE32, 0x0812A120, 0xebffffca);
}

int _MCP_ReadCOSXml_patch(uint32_t u1, uint32_t u2, MCPPPrepareTitleInfo *xmlData) {
    int (*const real_MCP_ReadCOSXml_patch)(uint32_t u1, uint32_t u2, MCPPPrepareTitleInfo * xmlData) = (void *) 0x050024ec + 1; //+1 for thumb

    int res = real_MCP_ReadCOSXml_patch(u1, u2, xmlData);

    /*
    For some reason ONE PIECE Unlimited World Red softlocks when it has full FSA permissions.
    */
    if (xmlData->titleId != 0x0005000010175C00 && // ONE PIECE Unlimited World Red USA
        xmlData->titleId != 0x0005000010175D00 && // ONE PIECE Unlimited World Red EUR
        xmlData->titleId != 0x0005000010148000) { // ONE PIECE Unlimited World Red JPN

        // Give us sd access!
        xmlData->permissions[4].mask = 0xFFFFFFFFFFFFFFFF;
    }
    /*
    For some reason Mass Effects 3 softlocks when it has full ACP permissions.
    */
    if (xmlData->titleId != 0x000500001010DC00 && // Mass Effect 3 Special Edition USA
        xmlData->titleId != 0x000500001010F500 && // Mass Effect 3 Special Edition EUR
        xmlData->titleId != 0x0005000010113000) { // Mass Effect 3 Special Edition JPN

        // Give all titles permission to use ACP
        xmlData->permissions[10].mask = 0xFFFFFFFFFFFFFFFF;
    }

    // if we replace the RPX we want to increase the max_codesize and give us full permission!
    if (hasHomebrewReplacements()) {
        if (xmlData->titleId == 0x000500101004E000 || // H&S
            xmlData->titleId == 0x000500101004E100 ||
            xmlData->titleId == 0x000500101004E200 ||
            xmlData->titleId == 0x000500101004C000 || // Daily log
            xmlData->titleId == 0x000500101004C100 ||
            xmlData->titleId == 0x000500101004C200) {
            xmlData->codegen_size = 0x02000000;
            xmlData->codegen_core = 0x80000001;
            xmlData->max_size     = 0x40000000;

            // Set maximum codesize to 64 MiB
            xmlData->max_codesize  = 0x04000000;
            xmlData->avail_size    = 0;
            xmlData->overlay_arena = 0;

            bool dlpPatched = false;

            // Give us full permissions everywhere
            for (uint32_t i = 0; i < 19; i++) {
                // Add DLP permission group to all titles
                if (!dlpPatched && xmlData->permissions[i].group == 0) {
                    xmlData->permissions[i].group = 25; // DLP
                    dlpPatched                    = true;
                }

                xmlData->permissions[i].mask = 0xFFFFFFFFFFFFFFFF;
            }

            xmlData->default_stack0_size   = 0;
            xmlData->default_stack1_size   = 0;
            xmlData->default_stack2_size   = 0;
            xmlData->default_redzone0_size = 0;
            xmlData->default_redzone1_size = 0;
            xmlData->default_redzone2_size = 0;
            xmlData->exception_stack0_size = 0x00001000;
            xmlData->exception_stack1_size = 0x00001000;
            xmlData->exception_stack2_size = 0x00001000;
        }
    }

    // WiiU USB Loader: a game in the Daily Log host gets its own memory layout (permissions stay boosted).
    if (gUsbldrCosValid && hasUsbldrGameReplacement() &&
        (xmlData->titleId == 0x000500101004C000 || xmlData->titleId == 0x000500101004C100 || xmlData->titleId == 0x000500101004C200)) {
// 0xFFFFFFFF: the game's cos.xml doesn't have the field, keep the host's value.
#define USBLDR_SET(field, value) \
    if ((value) != 0xFFFFFFFF) xmlData->field = (value)
        USBLDR_SET(max_size, gUsbldrCos.max_size);
        USBLDR_SET(avail_size, gUsbldrCos.avail_size);
        USBLDR_SET(codegen_size, gUsbldrCos.codegen_size);
        USBLDR_SET(codegen_core, gUsbldrCos.codegen_core);
        USBLDR_SET(max_codesize, gUsbldrCos.max_codesize);
        USBLDR_SET(overlay_arena, gUsbldrCos.overlay_arena);
        USBLDR_SET(num_workarea_heap_blocks, gUsbldrCos.num_workarea_heap_blocks);
        USBLDR_SET(num_codearea_heap_blocks, gUsbldrCos.num_codearea_heap_blocks);
        USBLDR_SET(default_stack0_size, gUsbldrCos.default_stack_size[0]);
        USBLDR_SET(default_stack1_size, gUsbldrCos.default_stack_size[1]);
        USBLDR_SET(default_stack2_size, gUsbldrCos.default_stack_size[2]);
        USBLDR_SET(default_redzone0_size, gUsbldrCos.default_redzone_size[0]);
        USBLDR_SET(default_redzone1_size, gUsbldrCos.default_redzone_size[1]);
        USBLDR_SET(default_redzone2_size, gUsbldrCos.default_redzone_size[2]);
        USBLDR_SET(exception_stack0_size, gUsbldrCos.exception_stack_size[0]);
        USBLDR_SET(exception_stack1_size, gUsbldrCos.exception_stack_size[1]);
        USBLDR_SET(exception_stack2_size, gUsbldrCos.exception_stack_size[2]);
        USBLDR_SET(sdkVersion, gUsbldrCos.sdk_version);
#undef USBLDR_SET
        DEBUG_FUNCTION_LINE("[usbloadiine] game cos: max_size %08lX codesize %08lX codegen %08lX/%08lX overlay %lu sdk %lu\n",
                            xmlData->max_size, xmlData->max_codesize, xmlData->codegen_size, xmlData->codegen_core,
                            xmlData->overlay_arena, xmlData->sdkVersion);
    }

    // When the PPC Kernel reboots we replace the men.rpx to set up our PPC side again
    // for this the Wii U Menu temporarily gets replaced by our root.rpx and needs code gen access
    if (!gMemHookCompleted) {
        if (xmlData->titleId == 0x0005001010040000 ||  // Wii U Menu
            xmlData->titleId == 0x0005001010040100 ||  // Wii U Menu
            xmlData->titleId == 0x0005001010040200 ||  // Wii U Menu
            xmlData->titleId == 0x0005001010062000L || // System Transfer
            xmlData->titleId == 0x0005001010062100L || // System Transfer
            xmlData->titleId == 0x0005001010062200L) { // System Transfer

            xmlData->codegen_size = 0x02000000;
            xmlData->codegen_core = 0x80000001;
            xmlData->max_codesize = 0x02800000;
        }
    }

    return res;
}

extern int _startMainThread(void);

bool sInitIOPShellDone = false;
void InitIOPShell() {
    if (sInitIOPShellDone) return;
    svcCustomKernelCommand(KERNEL_WRITE32, 0xe4007828, 0xe3a00000);

    usleep(1000 * 10);

    int handle = svcOpen("/dev/testproc1", 0);
    if (handle > 0) {
        svcResume(handle);
        svcClose(handle);
    }
    sInitIOPShellDone = true;
}

/*  RPX replacement! Call this ioctl to replace the next loaded RPX with an arbitrary path.
    DO NOT RETURN 0, this affects the codepaths back in the IOSU code */
// WiiU USB Loader: MCP's title-prepare routine sets sdkVersion (0x1244) from the host's app.xml *after* ReadCOSXml, so a
// value set there is lost. This wraps the routine's last call (0x0501de6a, a copy into xmlData + 0x124C that runs on
// every path) and sets the game's SDK version afterwards. The original call gets all four argument registers unchanged.
int _MCP_PrepareTitleTail_patch(uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    int (*const real_call)(uint32_t, uint32_t, uint32_t, uint32_t) = (void *) (0x05058ff8 + 1); // +1 for thumb
    int res                                                       = real_call(a0, a1, a2, a3);

    MCPPPrepareTitleInfo *xmlData = (MCPPPrepareTitleInfo *) (a0 - 0x124C);
    if (gUsbldrCosValid && hasUsbldrGameReplacement() && gUsbldrCos.sdk_version != 0 && gUsbldrCos.sdk_version != 0xFFFFFFFF &&
        (xmlData->titleId == 0x000500101004C000 || xmlData->titleId == 0x000500101004C100 || xmlData->titleId == 0x000500101004C200)) {
        DEBUG_FUNCTION_LINE("[usbloadiine] sdkVersion %lu -> %lu (game's app.xml)\n", xmlData->sdkVersion, gUsbldrCos.sdk_version);
        xmlData->sdkVersion = gUsbldrCos.sdk_version;
    }
    return res;
}

int _MCP_ioctl100_patch(ipcmessage *msg) {
    if (msg->ioctl.buffer_in && msg->ioctl.length_in >= 4) {
        int command = msg->ioctl.buffer_in[0];

        switch (command) {
            case IPC_CUSTOM_MEN_RPX_HOOK_COMPLETED: {
                gMemHookCompleted = true;
                break;
            }
            case IPC_CUSTOM_LOAD_CUSTOM_RPX: {
                if (msg->ioctl.length_in >= sizeof(MochaRPXLoadInfo) + 4) {
                    int target = msg->ioctl.buffer_in[0x04 / 0x04];
                    if (target == LOAD_RPX_TARGET_EXTRA_REVERT_PREPARE) {
                        return 0;
                    }
                    if (target != LOAD_RPX_TARGET_SD_CARD) {
                        return 29;
                    }
                    uint32_t filesize   = msg->ioctl.buffer_in[0x08 / 0x04];
                    uint32_t fileoffset = msg->ioctl.buffer_in[0x0C / 0x04];
                    char *str_ptr       = (char *) &msg->ioctl.buffer_in[0x10 / 0x04];

                    RPXFileReplacements *newReplacement = svcAlloc(0xCAFF, sizeof(RPXFileReplacements));
                    if (newReplacement == NULL) {
                        DEBUG_FUNCTION_LINE("Failed to allocate memory on heap\n");
                        return 22;
                    }

                    memset(newReplacement, 0, sizeof(*newReplacement));

                    strncpy(newReplacement->replacementPath, str_ptr, sizeof(newReplacement->replacementPath) - 1);
                    newReplacement->fileOffset = fileoffset;
                    newReplacement->fileSize   = filesize;
                    newReplacement->lifetime   = REPLACEMENT_LIFETIME_ONE_RPX_LAUNCH;
                    newReplacement->relativeTo = PATH_RELATIVE_TO_SD_ROOT;
                    newReplacement->type       = REPLACEMENT_TYPE_HOMEBREW_RPX;

                    if (!addDynamicReplacement(newReplacement)) {
                        DEBUG_FUNCTION_LINE("addDynamicReplacement failed, abort redirecting %s\n", newReplacement->replacementPath);
                        svcFree(0xCAFF, newReplacement);
                        return 22;
                    }

                    DEBUG_FUNCTION_LINE("Will load %s for next title from target: %d (offset %lu, filesize %lu)\n",
                                        newReplacement->replacementPath, target, fileoffset, filesize);
                    return 0;
                } else {
                    return 29;
                }
                break;
            }
            case IPC_CUSTOM_START_MCP_THREAD: {
                svcCustomKernelCommand(KERNEL_WRITE32, 0xe4007828, 0xe3a00000);

                usleep(1000 * 10);

                int handle = svcOpen("/dev/testproc1", 0);
                if (handle > 0) {
                    svcResume(handle);
                    svcClose(handle);
                }

                _startMainThread();
                return 0;
                break;
            }
            case IPC_CUSTOM_COPY_ENVIRONMENT_PATH: {
                if (msg->ioctl.buffer_io && msg->ioctl.length_io >= 0x100) {
                    strncpy((char *) msg->ioctl.buffer_io, (void *) 0x0511FF00, 0xFF);
                    return 0;
                } else {
                    return 29;
                }
            }
            case IPC_CUSTOM_START_USB_LOGGING: {
                if (*((uint32_t *) 0x050290dc) == 0x42424242) {
                    // Skip syslog after a reload
                    break;
                }

                InitIOPShell();

                // set the flag to not run this twice.
                svcCustomKernelCommand(KERNEL_WRITE32, 0x050290dc, 0x42424242);

                // Patch MCP debugmode check for usb syslog
                svcCustomKernelCommand(KERNEL_WRITE32, 0x050290d8, 0x20004770);

                usleep(1000 * 10);

                int handle = svcOpen("/dev/usb_syslog", 0);
                if (handle > 0) {
                    svcResume(handle);
                    svcClose(handle);
                }

                bool showCompleteLog = msg->ioctl.buffer_in && msg->ioctl.length_in >= 0x08 && msg->ioctl.buffer_in[1] == 1;
                if (!showCompleteLog) {
                    gSkipSyslogCatchUpForUSBOutput = true;
                }

                break;
            }
            case IPC_CUSTOM_START_IOPSHELL_SERVER: {
                InitIOPShell();
                break;
            }
            case IPC_CUSTOM_START_TCP_LOGGING: {
                bool useIPFilter  = false;
                uint32_t ipFilter = 0;
                if (msg->ioctl.buffer_in && msg->ioctl.length_in >= 0x0C) {
                    useIPFilter = msg->ioctl.buffer_in[1] == 1;
                    ipFilter    = msg->ioctl.buffer_in[2];
                }

                TCPSyslogStartThread(useIPFilter, ipFilter);
                break;
            }
            case IPC_CUSTOM_STOP_TCP_LOGGING: {
                TCPSyslogEndThread();
                break;
            }
            case IPC_CUSTOM_USBLDR_SET_CODE_MAP: {
                return usbldrMapSet(msg);
            }
            case IPC_CUSTOM_USBLDR_SET_CODE_DIR: {
                if (msg->ioctl.length_in < sizeof(USBLDRCodeDirInfo) + 4) {
                    return 29;
                }
                USBLDRCodeDirInfo *info = (USBLDRCodeDirInfo *) &msg->ioctl.buffer_in[1];
                if (strncmp(info->codeDir, USBLDR_MAP_CODEDIR, sizeof(USBLDR_MAP_CODEDIR)) != 0) {
                    usbldrMapFree(); // this game's code is on the SD card
                }

                RPXFileReplacements *newReplacement = svcAlloc(0xCAFF, sizeof(RPXFileReplacements));
                if (newReplacement == NULL) {
                    DEBUG_FUNCTION_LINE("[usbloadiine] Failed to allocate memory on heap\n");
                    return 22;
                }
                memset(newReplacement, 0, sizeof(*newReplacement));
                strncpy(newReplacement->replacementPath, info->codeDir, sizeof(newReplacement->replacementPath) - 1);
                strncpy(newReplacement->replaceName, info->rpxName, sizeof(newReplacement->replaceName) - 1);
                newReplacement->relativeTo = PATH_RELATIVE_TO_SD_ROOT;
                newReplacement->type       = REPLACEMENT_TYPE_USBLDR_GAME_CODE_DIR;
                // Survives the whole next app (its main RPX and all .rpl loads); removed when the app after it starts.
                newReplacement->lifetime = REPLACEMENT_LIFETIME_DURING_RPX_REPLACEMENT;

                gUsbldrCosValid = false;
                if (msg->ioctl.length_in >= sizeof(USBLDRCodeDirInfo) + sizeof(USBLDRCosValues) + 4) {
                    memcpy(&gUsbldrCos, (uint8_t *) info + sizeof(USBLDRCodeDirInfo), sizeof(gUsbldrCos));
                    gUsbldrCosValid = gUsbldrCos.magic == USBLDR_COS_MAGIC && gUsbldrCos.max_size != 0 &&
                                      gUsbldrCos.max_size != 0xFFFFFFFF;
                }

                if (!addDynamicReplacement(newReplacement)) {
                    DEBUG_FUNCTION_LINE("[usbloadiine] addDynamicReplacement failed\n");
                    svcFree(0xCAFF, newReplacement);
                    return 22;
                }
                DEBUG_FUNCTION_LINE("[usbloadiine] Next H&S launch runs %s from sd:/%s\n", newReplacement->replaceName,
                                    newReplacement->replacementPath);
                return 0;
            }
            case IPC_CUSTOM_GET_MOCHA_API_VERSION: {
                static bool sMarkerLogged = false;
                if (!sMarkerLogged) {
                    sMarkerLogged = true;
                    // Proves the self-built Mocha fork is the one running.
                    DEBUG_FUNCTION_LINE("[usbloadiine] Mocha fork active (code dir command 0x%X)\n", IPC_CUSTOM_USBLDR_SET_CODE_DIR);
                }
                if (msg->ioctl.buffer_io && msg->ioctl.length_io >= 8) {
                    msg->ioctl.buffer_io[0] = 0xCAFEBABE;
                    msg->ioctl.buffer_io[1] = MOCHA_API_VERSION;
                    return 0;
                } else {
                    return 29;
                }
                break;
            }
            default: {
            }
        }
    } else {
        return 29;
    }
    return 0;
}
