/*
 * kernel.h - Xbox Kernel Replacement Layer
 *
 * Master header for the Xbox kernel function replacements.
 * Defines Xbox NT types, status codes, and all xbox_* function prototypes.
 *
 * The original Xbox kernel uses a subset of the Windows NT kernel API
 * with some Xbox-specific extensions. Key differences from Windows NT:
 *   - OBJECT_ATTRIBUTES.ObjectName is PANSI_STRING (not PUNICODE_STRING)
 *   - File paths use Xbox device notation (\Device\CdRom0\, D:\, T:\, etc.)
 *   - 32-bit x86 only, __stdcall calling convention for kernel functions
 *   - IRQL levels used for synchronization (simulated on Windows)
 */

#ifndef XBOX_KERNEL_H
#define XBOX_KERNEL_H

/*
 * NT type vocabulary. On Windows this resolves to <windows.h>; on Linux it
 * provides the same types natively (see src/platform/xbox_winnt.h).
 */
#include "platform/xbox_winnt.h"
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * Xbox NT Type Definitions
 * ============================================================================ */

typedef LONG NTSTATUS;
typedef UCHAR KIRQL, *PKIRQL;
typedef CCHAR KPROCESSOR_MODE;
typedef LONG KPRIORITY;

/* Processor modes.
 *
 * Enum constants, not #defines. "KernelMode" and "UserMode" are ordinary
 * words, and the Windows SDK uses both as struct member names: WINBOOL
 * KernelMode in <rpcasync.h>, and the KernelMode/UserMode bitfields of
 * SYSTEM_SUPPORTED_PROCESSOR_ARCHITECTURES_INFORMATION in <winnt.h>. An
 * object-like macro rewrites those declarations to "WINBOOL 0;" in any
 * translation unit that reaches an SDK header after this one -- which is
 * every kernel .c file under MinGW. Enum constants sit in the ordinary
 * identifier namespace; struct members have their own, so the names coexist.
 * The values are what they were. */
enum {
    KernelMode = 0,
    UserMode   = 1
};

/* IRQL levels (Xbox uses same NT IRQL model) */
#define PASSIVE_LEVEL   0
#define APC_LEVEL       1
#define DISPATCH_LEVEL  2

/*
 * NTSTATUS codes - guard each against Windows SDK redefinition.
 * winnt.h defines a few of these (STATUS_PENDING, STATUS_INVALID_HANDLE, etc.)
 */
#ifndef STATUS_SUCCESS
#define STATUS_SUCCESS                  ((NTSTATUS)0x00000000L)
#endif
#ifndef STATUS_ABANDONED
#define STATUS_ABANDONED                ((NTSTATUS)0x00000080L)
#endif
#ifndef STATUS_ALERTED
#define STATUS_ALERTED                  ((NTSTATUS)0x00000101L)
#endif
#ifndef STATUS_TIMEOUT
#define STATUS_TIMEOUT                  ((NTSTATUS)0x00000102L)
#endif
#ifndef STATUS_PENDING
#define STATUS_PENDING                  ((NTSTATUS)0x00000103L)
#endif
#ifndef STATUS_BUFFER_OVERFLOW
#define STATUS_BUFFER_OVERFLOW          ((NTSTATUS)0x80000005L)
#endif
#ifndef STATUS_NO_MORE_FILES
#define STATUS_NO_MORE_FILES            ((NTSTATUS)0x80000006L)
#endif
#ifndef STATUS_UNSUCCESSFUL
#define STATUS_UNSUCCESSFUL             ((NTSTATUS)0xC0000001L)
#endif
#ifndef STATUS_NOT_IMPLEMENTED
#define STATUS_NOT_IMPLEMENTED          ((NTSTATUS)0xC0000002L)
#endif
#ifndef STATUS_INFO_LENGTH_MISMATCH
#define STATUS_INFO_LENGTH_MISMATCH     ((NTSTATUS)0xC0000004L)
#endif
#ifndef STATUS_INVALID_HANDLE
#define STATUS_INVALID_HANDLE           ((NTSTATUS)0xC0000008L)
#endif
#ifndef STATUS_INVALID_INFO_CLASS
#define STATUS_INVALID_INFO_CLASS       ((NTSTATUS)0xC0000003L)
#endif
#ifndef STATUS_INVALID_PARAMETER
#define STATUS_INVALID_PARAMETER        ((NTSTATUS)0xC000000DL)
#endif
#ifndef STATUS_NO_SUCH_FILE
#define STATUS_NO_SUCH_FILE             ((NTSTATUS)0xC000000FL)
#endif
#ifndef STATUS_END_OF_FILE
#define STATUS_END_OF_FILE              ((NTSTATUS)0xC0000011L)
#endif
#ifndef STATUS_NO_MEMORY
#define STATUS_NO_MEMORY                ((NTSTATUS)0xC0000017L)
#endif
#ifndef STATUS_CONFLICTING_ADDRESSES
#define STATUS_CONFLICTING_ADDRESSES    ((NTSTATUS)0xC0000018L)
#endif
#ifndef STATUS_ALREADY_COMMITTED
#define STATUS_ALREADY_COMMITTED        ((NTSTATUS)0xC0000021L)
#endif
#ifndef STATUS_ACCESS_DENIED
#define STATUS_ACCESS_DENIED            ((NTSTATUS)0xC0000022L)
#endif
#ifndef STATUS_OBJECT_NAME_INVALID
#define STATUS_OBJECT_NAME_INVALID      ((NTSTATUS)0xC0000033L)
#endif
#ifndef STATUS_OBJECT_NAME_NOT_FOUND
#define STATUS_OBJECT_NAME_NOT_FOUND    ((NTSTATUS)0xC0000034L)
#endif
#ifndef STATUS_OBJECT_NAME_COLLISION
#define STATUS_OBJECT_NAME_COLLISION    ((NTSTATUS)0xC0000035L)
#endif
#ifndef STATUS_OBJECT_PATH_NOT_FOUND
#define STATUS_OBJECT_PATH_NOT_FOUND    ((NTSTATUS)0xC000003AL)
#endif
#ifndef STATUS_MUTANT_NOT_OWNED
#define STATUS_MUTANT_NOT_OWNED         ((NTSTATUS)0xC0000046L)
#endif

#ifndef STATUS_INVALID_DEVICE_REQUEST
#define STATUS_INVALID_DEVICE_REQUEST   ((NTSTATUS)0xC0000010L)
#endif

#ifndef STATUS_INSUFFICIENT_RESOURCES
#define STATUS_INSUFFICIENT_RESOURCES   ((NTSTATUS)0xC000009AL)
#endif
#ifndef STATUS_NOT_SUPPORTED
#define STATUS_NOT_SUPPORTED            ((NTSTATUS)0xC00000BBL)
#endif
#ifndef STATUS_TOO_MANY_OPENED_FILES
#define STATUS_TOO_MANY_OPENED_FILES    ((NTSTATUS)0xC000011FL)
#endif
#ifndef STATUS_INTERNAL_ERROR
#define STATUS_INTERNAL_ERROR           ((NTSTATUS)0xC00000E5L)
#endif
#ifndef STATUS_CANCELLED
#define STATUS_CANCELLED                ((NTSTATUS)0xC0000120L)
#endif

#define NT_SUCCESS(Status)  (((NTSTATUS)(Status)) >= 0)

/* Xbox ANSI_STRING (Xbox kernel uses ANSI, not Unicode, for paths) */
typedef struct _XBOX_ANSI_STRING {
    USHORT Length;
    USHORT MaximumLength;
    PCHAR  Buffer;
} XBOX_ANSI_STRING, *PXBOX_ANSI_STRING;

/* Xbox UNICODE_STRING */
typedef struct _XBOX_UNICODE_STRING {
    USHORT Length;
    USHORT MaximumLength;
    PWCHAR Buffer;
} XBOX_UNICODE_STRING, *PXBOX_UNICODE_STRING;

/* Xbox OBJECT_ATTRIBUTES - uses ANSI_STRING for ObjectName */
typedef struct _XBOX_OBJECT_ATTRIBUTES {
    HANDLE          RootDirectory;
    PXBOX_ANSI_STRING ObjectName;
    ULONG           Attributes;
} XBOX_OBJECT_ATTRIBUTES, *PXBOX_OBJECT_ATTRIBUTES;

/* I/O Status Block */
typedef struct _XBOX_IO_STATUS_BLOCK {
    union {
        NTSTATUS Status;
        PVOID    Pointer;
    };
    ULONG_PTR Information;
} XBOX_IO_STATUS_BLOCK, *PXBOX_IO_STATUS_BLOCK;

/* File information classes used by NtQueryInformationFile / NtSetInformationFile */
typedef enum _XBOX_FILE_INFORMATION_CLASS {
    XboxFileDirectoryInformation        = 1,
    XboxFileBasicInformation            = 4,
    XboxFileStandardInformation         = 5,
    XboxFileInternalInformation         = 6,
    XboxFilePositionInformation         = 14,
    XboxFileNetworkOpenInformation      = 34,
    XboxFileStreamInformation           = 36,
    XboxFileDispositionInformation      = 13,
    XboxFileRenameInformation           = 10,
    XboxFileEndOfFileInformation        = 20,
    XboxFileAllocationInformation       = 19,
} XBOX_FILE_INFORMATION_CLASS;

/* Volume information classes */
typedef enum _XBOX_FS_INFORMATION_CLASS {
    XboxFileFsVolumeInformation     = 1,
    XboxFileFsSizeInformation       = 3,
    XboxFileFsDeviceInformation     = 4,
    XboxFileFsAttributeInformation  = 5,
    XboxFileFsFullSizeInformation   = 7,
} XBOX_FS_INFORMATION_CLASS;

/* FILE_BASIC_INFORMATION */
typedef struct _XBOX_FILE_BASIC_INFORMATION {
    LARGE_INTEGER CreationTime;
    LARGE_INTEGER LastAccessTime;
    LARGE_INTEGER LastWriteTime;
    LARGE_INTEGER ChangeTime;
    ULONG         FileAttributes;
} XBOX_FILE_BASIC_INFORMATION, *PXBOX_FILE_BASIC_INFORMATION;

/* FILE_STANDARD_INFORMATION */
typedef struct _XBOX_FILE_STANDARD_INFORMATION {
    LARGE_INTEGER AllocationSize;
    LARGE_INTEGER EndOfFile;
    ULONG         NumberOfLinks;
    BOOLEAN       DeletePending;
    BOOLEAN       Directory;
} XBOX_FILE_STANDARD_INFORMATION, *PXBOX_FILE_STANDARD_INFORMATION;

/* FILE_POSITION_INFORMATION */
typedef struct _XBOX_FILE_POSITION_INFORMATION {
    LARGE_INTEGER CurrentByteOffset;
} XBOX_FILE_POSITION_INFORMATION, *PXBOX_FILE_POSITION_INFORMATION;

/* FILE_END_OF_FILE_INFORMATION */
typedef struct _XBOX_FILE_END_OF_FILE_INFORMATION {
    LARGE_INTEGER EndOfFile;
} XBOX_FILE_END_OF_FILE_INFORMATION, *PXBOX_FILE_END_OF_FILE_INFORMATION;

/* FILE_DISPOSITION_INFORMATION */
typedef struct _XBOX_FILE_DISPOSITION_INFORMATION {
    BOOLEAN DeleteFile;
} XBOX_FILE_DISPOSITION_INFORMATION, *PXBOX_FILE_DISPOSITION_INFORMATION;

/* FILE_NETWORK_OPEN_INFORMATION (used by NtQueryFullAttributesFile) */
typedef struct _XBOX_FILE_NETWORK_OPEN_INFORMATION {
    LARGE_INTEGER CreationTime;
    LARGE_INTEGER LastAccessTime;
    LARGE_INTEGER LastWriteTime;
    LARGE_INTEGER ChangeTime;
    LARGE_INTEGER AllocationSize;
    LARGE_INTEGER EndOfFile;
    ULONG         FileAttributes;
} XBOX_FILE_NETWORK_OPEN_INFORMATION, *PXBOX_FILE_NETWORK_OPEN_INFORMATION;

/* FILE_DIRECTORY_INFORMATION (NtQueryDirectoryFile) */
typedef struct _XBOX_FILE_DIRECTORY_INFORMATION {
    ULONG         NextEntryOffset;
    ULONG         FileIndex;
    LARGE_INTEGER CreationTime;
    LARGE_INTEGER LastAccessTime;
    LARGE_INTEGER LastWriteTime;
    LARGE_INTEGER ChangeTime;
    LARGE_INTEGER EndOfFile;
    LARGE_INTEGER AllocationSize;
    ULONG         FileAttributes;
    ULONG         FileNameLength;
    CHAR          FileName[1]; /* Variable length */
} XBOX_FILE_DIRECTORY_INFORMATION, *PXBOX_FILE_DIRECTORY_INFORMATION;

/* FS_SIZE_INFORMATION */
typedef struct _XBOX_FILE_FS_SIZE_INFORMATION {
    LARGE_INTEGER TotalAllocationUnits;
    LARGE_INTEGER AvailableAllocationUnits;
    ULONG         SectorsPerAllocationUnit;
    ULONG         BytesPerSector;
} XBOX_FILE_FS_SIZE_INFORMATION, *PXBOX_FILE_FS_SIZE_INFORMATION;

/* FILE_INTERNAL_INFORMATION: the file's index on its volume */
typedef struct _XBOX_FILE_INTERNAL_INFORMATION {
    LARGE_INTEGER IndexNumber;
} XBOX_FILE_INTERNAL_INFORMATION, *PXBOX_FILE_INTERNAL_INFORMATION;

/* FS_VOLUME_INFORMATION. The NT layout, but the label is OCHAR, a byte, like
 * every other name the Xbox kernel takes, so it starts at offset 17, not 18.
 * VolumeLabelLength counts bytes. */
typedef struct _XBOX_FILE_FS_VOLUME_INFORMATION {
    LARGE_INTEGER VolumeCreationTime;
    ULONG         VolumeSerialNumber;
    ULONG         VolumeLabelLength;
    BOOLEAN       SupportsObjects;
    CHAR          VolumeLabel[1]; /* Variable length */
} XBOX_FILE_FS_VOLUME_INFORMATION, *PXBOX_FILE_FS_VOLUME_INFORMATION;

/* Memory statistics */
typedef struct _XBOX_MM_STATISTICS {
    ULONG Length;
    ULONG TotalPhysicalPages;
    ULONG AvailablePages;
    ULONG VirtualMemoryBytesCommitted;
    ULONG VirtualMemoryBytesReserved;
    ULONG CachePagesCommitted;
    ULONG PoolPagesCommitted;
    ULONG StackPagesCommitted;
    ULONG ImagePagesCommitted;
} XBOX_MM_STATISTICS, *PXBOX_MM_STATISTICS;

/* Xbox TIME_FIELDS (same as Windows) */
typedef struct _XBOX_TIME_FIELDS {
    SHORT Year;
    SHORT Month;
    SHORT Day;
    SHORT Hour;
    SHORT Minute;
    SHORT Second;
    SHORT Milliseconds;
    SHORT Weekday;
} XBOX_TIME_FIELDS, *PXBOX_TIME_FIELDS;

/* Xbox hardware info */
typedef struct _XBOX_HARDWARE_INFO {
    ULONG Flags;
    UCHAR GpuRevision;
    UCHAR McpRevision;
    UCHAR Reserved[2];
} XBOX_HARDWARE_INFO;

/* Xbox kernel version */
typedef struct _XBOX_KRNL_VERSION {
    USHORT Major;
    USHORT Minor;
    USHORT Build;
    USHORT Qfe;
} XBOX_KRNL_VERSION;

/* XBE Section Header (for XeLoadSection/XeUnloadSection) */
typedef struct _XBE_SECTION_HEADER {
    ULONG Flags;
    PVOID VirtualAddress;
    ULONG VirtualSize;
    ULONG RawAddress;
    ULONG RawSize;
    PCHAR SectionName;
    LONG  SectionReferenceCount;
    PUSHORT HeadSharedPageReferenceCount;
    PUSHORT TailSharedPageReferenceCount;
    BYTE  SectionDigest[20];
} XBE_SECTION_HEADER, *PXBE_SECTION_HEADER;

/* Launch data page */
typedef struct _XBOX_LAUNCH_DATA_PAGE {
    ULONG LaunchDataType;
    ULONG TitleId;
    CHAR  LaunchPath[520];
    ULONG Flags;
    UCHAR Pad[492];
    UCHAR LaunchData[3072];
} XBOX_LAUNCH_DATA_PAGE, *PXBOX_LAUNCH_DATA_PAGE;

/* Timer types */
typedef enum _XBOX_TIMER_TYPE {
    XboxNotificationTimer = 0,
    XboxSynchronizationTimer = 1
} XBOX_TIMER_TYPE;

/* Event types */
typedef enum _XBOX_EVENT_TYPE {
    XboxNotificationEvent = 0,
    XboxSynchronizationEvent = 1
} XBOX_EVENT_TYPE;

/* Forward declarations for kernel objects */
typedef struct _XBOX_KTIMER       XBOX_KTIMER, *PXBOX_KTIMER;
typedef struct _XBOX_KDPC         XBOX_KDPC, *PXBOX_KDPC;
typedef struct _XBOX_KINTERRUPT   XBOX_KINTERRUPT, *PXBOX_KINTERRUPT;

/* DPC routine prototype */
typedef VOID (*PKDEFERRED_ROUTINE)(
    PXBOX_KDPC Dpc,
    PVOID DeferredContext,
    PVOID SystemArgument1,
    PVOID SystemArgument2
);

/* Kernel Timer */
struct _XBOX_KTIMER {
    HANDLE      win32_timer;        /* Win32 timer-queue timer handle */
    HANDLE      win32_event;        /* Associated event for signaling */
    PXBOX_KDPC  Dpc;               /* Optional DPC to queue on expiry */
    BOOLEAN     Inserted;
    LONG        Period;
};

/* Deferred Procedure Call */
struct _XBOX_KDPC {
    PKDEFERRED_ROUTINE DeferredRoutine;
    PVOID              DeferredContext;
    PVOID              SystemArgument1;
    PVOID              SystemArgument2;
};

/* Interrupt object */
struct _XBOX_KINTERRUPT {
    PVOID   ServiceRoutine;
    PVOID   ServiceContext;
    ULONG   BusInterruptLevel;
    ULONG   Irql;
    BOOLEAN Connected;
};

/* Thread start routine (Xbox uses __stdcall) */
typedef VOID (__stdcall *PXBOX_SYSTEM_ROUTINE)(PVOID StartContext);

/* Pool types */
#define NonPagedPool    0
#define PagedPool       1

/* Contiguous / physical memory window. Mapped by xbox_MemoryLayoutInit;
 * MmAllocateContiguousMemory hands back addresses inside it, and
 * MmClaimGpuInstanceMemory reports GPU instance memory at its top. Shared so
 * the layout and the bridges cannot disagree about where it is. */
#define XBOX_CONTIG_BASE 0x80000000u
#define XBOX_CONTIG_SIZE (64u * 1024u * 1024u)

/* Default GPU instance size, used when a caller asks to claim everything. */
#define XBOX_GPU_INSTANCE_DEFAULT (128u * 1024u)

/* File access masks */
#define XBOX_FILE_READ_DATA         0x0001
#define XBOX_FILE_WRITE_DATA        0x0002
#define XBOX_FILE_APPEND_DATA       0x0004
#define XBOX_FILE_READ_ATTRIBUTES   0x0080
#define XBOX_FILE_WRITE_ATTRIBUTES  0x0100
#define XBOX_SYNCHRONIZE            0x00100000
#define XBOX_GENERIC_READ           0x80000000
#define XBOX_GENERIC_WRITE          0x40000000
#define XBOX_GENERIC_ALL            0x10000000
#define XBOX_DELETE                  0x00010000

/* File create disposition */
#define XBOX_FILE_SUPERSEDE         0x00000000
#define XBOX_FILE_OPEN              0x00000001
#define XBOX_FILE_CREATE            0x00000002
#define XBOX_FILE_OPEN_IF           0x00000003
#define XBOX_FILE_OVERWRITE         0x00000004
#define XBOX_FILE_OVERWRITE_IF      0x00000005

/* File create options */
#define XBOX_FILE_DIRECTORY_FILE        0x00000001
#define XBOX_FILE_NON_DIRECTORY_FILE    0x00000040
#define XBOX_FILE_SYNCHRONOUS_IO_ALERT  0x00000010
#define XBOX_FILE_SYNCHRONOUS_IO_NONALERT 0x00000020
#define XBOX_FILE_NO_INTERMEDIATE_BUFFERING 0x00000008

/* File attributes */
#define XBOX_FILE_ATTRIBUTE_READONLY    0x00000001
#define XBOX_FILE_ATTRIBUTE_HIDDEN      0x00000002
#define XBOX_FILE_ATTRIBUTE_SYSTEM      0x00000004
#define XBOX_FILE_ATTRIBUTE_DIRECTORY   0x00000010
#define XBOX_FILE_ATTRIBUTE_ARCHIVE     0x00000020
#define XBOX_FILE_ATTRIBUTE_NORMAL      0x00000080

/* Wait constants */
#define XBOX_WAIT_OBJECT_0  0

/* SHA context for crypto */
typedef struct _XBOX_SHA_CONTEXT {
    ULONG State[5];
    ULONG Count[2];
    UCHAR Buffer[64];
} XBOX_SHA_CONTEXT, *PXBOX_SHA_CONTEXT;

/* RC4 key for crypto */
typedef struct _XBOX_RC4_CONTEXT {
    UCHAR S[256];
    UCHAR i;
    UCHAR j;
} XBOX_RC4_CONTEXT, *PXBOX_RC4_CONTEXT;

/* I/O completion callback */
typedef VOID (*PIO_APC_ROUTINE)(
    PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    ULONG Reserved
);

/* ============================================================================
 * Thunk Table
 * ============================================================================ */

/*
 * The kernel thunk table is an array of function pointers at a game-specific VA.
 * The address is parsed from the XBE header at runtime. Game code calls kernel
 * functions via: call [thunk_addr]. We fill this table with our xbox_* implementations.
 *
 * Legacy define for backward compatibility (Burnout 3 address).
 * New code should use xbox_kernel_set_thunk_address() instead.
 */
#define XBOX_KERNEL_THUNK_TABLE_BASE  0x0036B7C0  /* default; overridden at runtime */
/* The real kernel's export directory has 378 slots, of which 371 are exported
 * (ordinals 367-373 are null). Verified identical in xboxkrnl.exe from builds
 * 3944, 4039 and 5455, so this is stable across the console's life. The old
 * value of 366 was short by 12 and bounds the per-slot arrays, so a title
 * importing more than 366 kernel functions would have overrun them.
 *
 * Note the kernel exports by ordinal only -- its export directory carries no
 * name table -- which is why ordinal->name mappings are reverse-engineered
 * (see KERNEL_EXPORTS in tools/xbe_parser). We have no names for 374-378.
 */
#define XBOX_KERNEL_THUNK_TABLE_SIZE  378  /* export slots in xboxkrnl.exe */

/**
 * Set the kernel thunk table address for the current game.
 * Call this BEFORE xbox_kernel_bridge_init(). The address is parsed
 * from the XBE header's KernelImageThunkAddress field.
 * If not called, the default (a legacy title's 0x0036B7C0) is used.
 */
void xbox_kernel_set_thunk_address(uint32_t xbox_va, uint32_t count);

/**
 * Get the kernel thunk table address and entry count currently in effect.
 * Set during memory layout init from the XBE header. *xbox_va/*count are
 * zeroed if never configured.
 */
void xbox_kernel_get_thunk_address(uint32_t *xbox_va, uint32_t *count);

extern ULONG_PTR xbox_kernel_thunk_table[XBOX_KERNEL_THUNK_TABLE_SIZE];

/* Initialize the thunk table - must be called before game code runs */
void xbox_kernel_init(void);
void xbox_kernel_shutdown(void);

/* Resolve a kernel ordinal to a function/data pointer */
ULONG_PTR xbox_resolve_ordinal(ULONG ordinal);

/* Kernel bridge (kernel_bridge.c) - resolve kernel thunks in Xbox memory */
void xbox_kernel_bridge_init(void);

/* The [KERNEL] summary block (calls since boot, the latest call, the six
 * most-called ordinals), once per process with why in its first line. The
 * exit paths and the watchdog's hang report print it. */
void xbox_kernel_summary_report(const char *why);

/* RECOMP_TRACE=suspend[=va] (kernel_suspend_trace.c): the thread suspend and
 * resume bridges note each call (kind 0 suspend, 1 resume; target is the
 * guest's handle or thread object), and a host thread prints a [SUSPEND]
 * line once a second, with the guest dword at va. Off, Note returns on one
 * cached word. Format writes one line and starts the next second's ranges;
 * Start (from the bridge init) starts the reporter once. */
int      xbox_SuspendTraceOn(void);
uint32_t xbox_SuspendTraceVa(void);
void     xbox_SuspendTraceNote(int kind, uint32_t target, NTSTATUS status,
                               uint32_t prev);
/* A full line: 64 targets at about 150 characters each. */
#define XBOX_SUSPEND_TRACE_LINE 10240
size_t   xbox_SuspendTraceFormat(char *buf, size_t n, uint32_t t_s);
void     xbox_SuspendTraceStart(void);

/**
 * Per-title kernel ordinal remap.
 *
 * The bridge routes ordinals with one hardcoded table -- the ordinal ABI of the
 * XDK it was written against (Halo's 3911 / Crimson's 5659). A title built with
 * a different XDK numbers the same kernel functions differently: Burnout 3's
 * XDK 5849 has HalRequestSoftwareInterrupt at 49 where the older XDKs have
 * HalReturnToFirmware. Without this, swapping such a title onto the shared kernel
 * misroutes it (Burnout 3 exited via HalReturnToFirmware during engine setup).
 *
 * `map[title_ordinal] = canonical_ordinal` translates a title's ordinals into
 * the kernel's canonical space before every routing decision. An entry of 0
 * (or a title_ordinal past `count`) means identity -- no title needs a real
 * ordinal 0. Call BEFORE xbox_kernel_bridge_init. A title whose XDK already
 * matches the kernel calls nothing and gets identity, so existing titles are
 * unaffected. Generate the map with tools/kernel_audit/gen_ordinal_remap.py.
 */
void xbox_kernel_set_ordinal_remap(const unsigned short *map, int count);

/* ============================================================================
 * Path Translation (kernel_path.c)
 * ============================================================================ */

/* Initialize path translation with base directories. With save_dir NULL the
 * root is the toolkit default: <base>/xboxrecomp/<title id> once the title id
 * is known (xbox_path_set_title_id), where <base> is $XDG_DATA_HOME or
 * ~/.local/share (POSIX) and %LOCALAPPDATA% (Windows); <base>/xboxrecomp
 * before that. A per-title root copies the title's saves from
 * <base>/xboxrecomp once (xbox_path_adopt_legacy_saves). */
void xbox_path_init(const char* game_dir, const char* save_dir);
/* Run at the end of xbox_path_init, before any guest code (a netplay
 * session's handshake, enhance_net.c). NULL: nothing. */
extern void (*g_xbox_path_ready_hook)(void);
/* Init again on another hard disk root, with its own saves (the session's
 * scratch disk): RECOMP_SAVE_DIR is cleared, the game dir kept. Before any
 * guest code only. */
void xbox_path_reinit(const char* hdd_dir);

/* The running title's id, which names the default root above.
 * xbox_MemoryLayoutInit sets it from the XBE certificate; 0 clears it. */
void xbox_path_set_title_id(uint32_t title_id);
uint32_t xbox_path_title_id(void);
/* The certificate's title name (UTF-16, up to max_chars), kept as UTF-8 for
 * the Saves page; "" until xbox_MemoryLayoutInit sets it. */
void xbox_path_set_title_name(const uint16_t *name, int max_chars);
const char *xbox_path_title_name(void);

/* Copy UDATA/<tid> and TDATA/<tid> (tid as 8 lower-case hex digits) from
 * legacy_root to root, each only when root has no copy yet, and only once:
 * a marker file in root (.legacy-saves) stops later calls. legacy_root is
 * only read. UTF-8 paths. Returns the number of folders copied, 0 when there
 * was nothing to do, -1 when a copy failed (logged; the marker is not
 * written, so the next call tries again). */
int xbox_path_adopt_legacy_saves(const char *legacy_root, const char *root,
                                 uint32_t title_id);

/* The HDD root xbox_path_init settled on (its save_dir, or the toolkit
 * default), in UTF-8: where host-side files that belong with the title's
 * saves go, such as the D3D11 shader cache. 0 before xbox_path_init or when
 * it does not fit in n. */
int xbox_path_hdd_root(char *out, size_t n);

/* <HDD root>/ShaderCache with '/' on every host (Win32 takes it): the
 * host-side shader caches, the D3D11 dxbc folder and the composed shader
 * profile presets (slangp/). 0 as xbox_path_hdd_root. */
int xbox_path_shader_cache(char *out, size_t n);

/* The host folder behind UDATA (tdata 0) or TDATA (tdata 1), in UTF-8:
 * where the title's <tid> save folder lives, in the game dir when the saves
 * stayed there (see xbox_path_init). 0 as xbox_path_hdd_root. */
int xbox_path_save_root(int tdata, char *out, size_t n);

/* 1 when a guest path lands in the title's saves (UDATA, TDATA, and the T:
 * and U: fallbacks; not E:\CACHE), after the title's drive links. Relative
 * names are 0. For the Saves page's busy guard. */
int xbox_path_is_save(const char *xbox_path);

/* The Saves page's busy guard (kernel_file.c): 1 while the title has a file
 * open in its saves, or touched one (create, write, rename, delete, close)
 * within the last two seconds; an export or import waits until it is 0. */
int xbox_saves_busy(void);
/* Moves on every such touch: equal before and after a copy, nothing was
 * touched during it. */
unsigned xbox_saves_gen(void);
/* NtDuplicateObject of a handle: dup is tracked as src was, and src is
 * dropped when close_src. */
void xbox_saves_duplicated(HANDLE src, HANDLE dup, int close_src);

/* The console keys a save signature depends on (the HD and signature keys)
 * as a short id for the saves zip's manifest: "zero" while they are zero,
 * as every build so far leaves them, else 16 hex digits of a SHA-1. */
const char *xbox_saves_keys_id(void);

/*
 * Character type of a translated host path. The Win32 file APIs take wide
 * chars; POSIX takes bytes. kernel_path.c and kernel_file.c are split on
 * _WIN32 and each side uses the matching type.
 */
#if defined(_WIN32)
typedef WCHAR xbox_host_char;
#else
typedef char  xbox_host_char;
#endif

/*
 * Translate an Xbox path to a host path.
 * Returns TRUE on success, FALSE if the path couldn't be translated.
 * host_path_buf must be at least MAX_PATH characters (not bytes).
 */
/* Host path produced by the most recent xbox_translate_path call. */
const wchar_t *xbox_LastHostPath(void);

BOOL xbox_translate_path(const char* xbox_path, xbox_host_char* host_path_buf, DWORD buf_size);

/*
 * Which tree a guest path lands in, from the same rule that translates it
 * (after the title's own drive links). Prints nothing and creates nothing,
 * so the missing-file report can ask without side effects. A name that is
 * not absolute (relative to a RootDirectory handle) is UNKNOWN: no rule
 * translates it.
 */
enum {
    XBOX_TREE_UNKNOWN = 0,
    XBOX_TREE_GAME,     /* the game files directory: D:, CdRom0, E:, C:, Y: */
    XBOX_TREE_HDD,      /* the HDD root: T:, U:, Z:, the cache partitions   */
    XBOX_TREE_USER,     /* the UDATA/TDATA saves and the E:\CACHE scratch   */
    XBOX_TREE_DEVICE,   /* a bare device: CdRom0, a PartitionN image        */
};
int xbox_path_tree(const char *xbox_path);
/* 1 with the rest below the root when a guest path lands in the cache
 * partition (<hdd>/Cache), 2 for a bare Partition3-5 device, else 0. */
int xbox_path_cache_rest(const char *xbox_path, char *out, size_t n);

/* 1 when the directory holding host_path exists (kernel_file.c, per backend). */
int xbox_host_parent_exists(const xbox_host_char *host_path);
/* Optional: a project sets this to see the guest paths the kernel translates
 * (for example to print who opened a file). NULL by default; called before the
 * path is translated, on the calling guest thread. Only paths a drive or
 * device rule matches reach it: partition images and unrecognised paths
 * do not. */
extern void (*g_xbox_path_hook)(const char *xbox_path);

/* ============================================================================
 * Pool Allocator (kernel_pool.c)
 * ============================================================================ */

PVOID   __stdcall xbox_ExAllocatePool(ULONG NumberOfBytes);
PVOID   __stdcall xbox_ExAllocatePoolWithTag(ULONG NumberOfBytes, ULONG Tag);
VOID    __stdcall xbox_ExFreePool(PVOID P);
ULONG   __stdcall xbox_ExQueryPoolBlockSize(PVOID PoolBlock);

/* ============================================================================
 * Runtime Library (kernel_rtl.c)
 * ============================================================================ */

VOID    __stdcall xbox_RtlInitAnsiString(PXBOX_ANSI_STRING DestinationString, const char* SourceString);
VOID    __stdcall xbox_RtlInitUnicodeString(PXBOX_UNICODE_STRING DestinationString, const WCHAR* SourceString);

NTSTATUS __stdcall xbox_RtlAnsiStringToUnicodeString(
    PXBOX_UNICODE_STRING DestinationString,
    PXBOX_ANSI_STRING SourceString,
    BOOLEAN AllocateDestinationString);

NTSTATUS __stdcall xbox_RtlUnicodeStringToAnsiString(
    PXBOX_ANSI_STRING DestinationString,
    PXBOX_UNICODE_STRING SourceString,
    BOOLEAN AllocateDestinationString);

BOOLEAN __stdcall xbox_RtlEqualString(PXBOX_ANSI_STRING String1, PXBOX_ANSI_STRING String2, BOOLEAN CaseInSensitive);
ULONG   __stdcall xbox_RtlCompareMemoryUlong(PVOID Source, ULONG Length, ULONG Pattern);

/* Name contended CRT locks by index instead of by address. */
void xbox_SetCrtLockTable(uint32_t table_va, uint32_t count);

/* Deliver file I/O APCs (ReadFileEx/WriteFileEx completions) at the issuing
 * thread's next alertable wait, which then returns STATUS_USER_APC, instead of
 * inline at the request. That is what the hardware does, and a title whose
 * completion routine clears a flag it sets *after* issuing the read needs it.
 * Off by default: the inline path is what every other title was brought up
 * on. Call before the guest runs. */
void xbox_SetDeferredIoApc(int on);

VOID    __stdcall xbox_RtlEnterCriticalSection(PRTL_CRITICAL_SECTION CriticalSection);
VOID    __stdcall xbox_RtlLeaveCriticalSection(PRTL_CRITICAL_SECTION CriticalSection);
BOOLEAN __stdcall xbox_RtlTryEnterCriticalSection(PRTL_CRITICAL_SECTION CriticalSection);
VOID    __stdcall xbox_RtlInitializeCriticalSection(PRTL_CRITICAL_SECTION CriticalSection);

ULONG   __stdcall xbox_RtlNtStatusToDosError(NTSTATUS Status);

BOOLEAN __stdcall xbox_RtlTimeFieldsToTime(PXBOX_TIME_FIELDS TimeFields, PLARGE_INTEGER Time);
VOID    __stdcall xbox_RtlTimeToTimeFields(PLARGE_INTEGER Time, PXBOX_TIME_FIELDS TimeFields);

VOID    __stdcall xbox_RtlUnwind(PVOID TargetFrame, PVOID TargetIp, PVOID ExceptionRecord, PVOID ReturnValue);
VOID    __stdcall xbox_RtlRaiseException(PVOID ExceptionRecord);
VOID    __stdcall xbox_RtlRip(PCHAR ApiName, PCHAR Expression, PCHAR Message);

int     __cdecl   xbox_RtlSnprintf(char* buffer, size_t count, const char* format, ...);
int     __cdecl   xbox_RtlSprintf(char* buffer, const char* format, ...);
int     __cdecl   xbox_RtlVsnprintf(char* buffer, size_t count, const char* format, va_list argptr);
int     __cdecl   xbox_RtlVsprintf(char* buffer, const char* format, va_list argptr);

/* ============================================================================
 * Memory Management (kernel_memory.c)
 * ============================================================================ */

PVOID   __stdcall xbox_MmAllocateContiguousMemory(ULONG NumberOfBytes);
PVOID   __stdcall xbox_MmAllocateContiguousMemoryEx(ULONG NumberOfBytes, ULONG_PTR LowestAcceptableAddress, ULONG_PTR HighestAcceptableAddress, ULONG Alignment, ULONG Protect);
VOID    __stdcall xbox_MmFreeContiguousMemory(PVOID BaseAddress);

PVOID   __stdcall xbox_MmAllocateSystemMemory(ULONG NumberOfBytes, ULONG Protect);
VOID    __stdcall xbox_MmFreeSystemMemory(PVOID BaseAddress, ULONG NumberOfBytes);

NTSTATUS __stdcall xbox_MmQueryStatistics(PXBOX_MM_STATISTICS MemoryStatistics);
PVOID   __stdcall xbox_MmMapIoSpace(ULONG_PTR PhysicalAddress, ULONG NumberOfBytes, ULONG Protect);
VOID    __stdcall xbox_MmUnmapIoSpace(PVOID BaseAddress, ULONG NumberOfBytes);
ULONG_PTR __stdcall xbox_MmGetPhysicalAddress(PVOID BaseAddress);

VOID    __stdcall xbox_MmPersistContiguousMemory(PVOID BaseAddress, ULONG NumberOfBytes, BOOLEAN Persist);
ULONG   __stdcall xbox_MmQueryAddressProtect(PVOID VirtualAddress);
VOID    __stdcall xbox_MmSetAddressProtect(PVOID BaseAddress, ULONG NumberOfBytes, ULONG NewProtect);
ULONG   __stdcall xbox_MmQueryAllocationSize(PVOID BaseAddress);
PVOID   __stdcall xbox_MmClaimGpuInstanceMemory(ULONG NumberOfBytes, PULONG NumberOfPaddingBytes);
VOID    __stdcall xbox_MmLockUnlockBufferPages(PVOID BaseAddress, ULONG NumberOfBytes, BOOLEAN UnlockPages);
VOID    __stdcall xbox_MmLockUnlockPhysicalPage(ULONG_PTR PhysicalAddress, BOOLEAN UnlockPage);
PVOID   __stdcall xbox_MmCreateKernelStack(ULONG NumberOfBytes, BOOLEAN DebuggerThread);
VOID    __stdcall xbox_MmDeleteKernelStack(PVOID StackBase, PVOID StackLimit);

NTSTATUS __stdcall xbox_NtAllocateVirtualMemory(PVOID* BaseAddress, ULONG_PTR ZeroBits, PSIZE_T RegionSize, ULONG AllocationType, ULONG Protect);
NTSTATUS __stdcall xbox_NtFreeVirtualMemory(PVOID* BaseAddress, PSIZE_T RegionSize, ULONG FreeType);
NTSTATUS __stdcall xbox_NtQueryVirtualMemory(PVOID BaseAddress, PVOID MemoryInformation, ULONG MemoryInformationLength, PULONG ReturnLength);

/* ============================================================================
 * File I/O (kernel_file.c)
 * ============================================================================ */

NTSTATUS __stdcall xbox_NtCreateFile(
    PHANDLE FileHandle, ACCESS_MASK DesiredAccess,
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PLARGE_INTEGER AllocationSize, ULONG FileAttributes, ULONG ShareAccess,
    ULONG CreateDisposition, ULONG CreateOptions);

NTSTATUS __stdcall xbox_NtOpenFile(
    PHANDLE FileHandle, ACCESS_MASK DesiredAccess,
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    ULONG ShareAccess, ULONG OpenOptions);

NTSTATUS __stdcall xbox_NtReadFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID Buffer, ULONG Length,
    PLARGE_INTEGER ByteOffset);

NTSTATUS __stdcall xbox_NtWriteFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID Buffer, ULONG Length,
    PLARGE_INTEGER ByteOffset);

NTSTATUS __stdcall xbox_NtClose(HANDLE Handle);
void xbox_dir_context_drop(HANDLE FileHandle);

NTSTATUS __stdcall xbox_NtDeleteFile(PXBOX_OBJECT_ATTRIBUTES ObjectAttributes);

NTSTATUS __stdcall xbox_NtQueryInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FileInformation, ULONG Length, XBOX_FILE_INFORMATION_CLASS FileInformationClass);

NTSTATUS __stdcall xbox_NtSetInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FileInformation, ULONG Length, XBOX_FILE_INFORMATION_CLASS FileInformationClass);

NTSTATUS __stdcall xbox_NtQueryVolumeInformationFile(
    HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FsInformation, ULONG Length, XBOX_FS_INFORMATION_CLASS FsInformationClass);

/* Fills an FS_VOLUME_INFORMATION reply into a Length-byte buffer, as NT
 * does: STATUS_INFO_LENGTH_MISMATCH below the fixed part, and
 * STATUS_BUFFER_OVERFLOW with the label cut short when it does not fit. Every
 * backend answers through this (kernel_file.c). */
NTSTATUS xbox_FsVolumeInformation(PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PVOID FsInformation, ULONG Length, ULONG SerialNumber, const char *Label);

/* The XBE header's init flags (offset 0x124). Their top two bits are the
 * utility drive's cluster size, which a cache partition then reports.
 * xbox_MemoryLayoutInit calls it; without the call it is 16 KB. */
void xbox_file_set_init_flags(uint32_t init_flags);
/* Sectors per cluster of a cache partition (the utility drive), from those
 * flags; the RAM cache answers its volume query with it too. */
ULONG xbox_utility_sectors_per_cluster(void);

/* NtSetInformationFile(FileRenameInformation), with the guest's
 * FILE_RENAME_INFORMATION already unpacked: its FileName is a guest pointer,
 * so only the bridge can read it. NewName->RootDirectory is a host HANDLE or
 * NULL; a bare name with no root renames within the file's own directory. */
NTSTATUS __stdcall xbox_RenameFileByHandle(
    HANDLE FileHandle, PXBOX_OBJECT_ATTRIBUTES NewName, BOOLEAN ReplaceIfExists);

NTSTATUS __stdcall xbox_NtFlushBuffersFile(HANDLE FileHandle, PXBOX_IO_STATUS_BLOCK IoStatusBlock);

NTSTATUS __stdcall xbox_NtQueryFullAttributesFile(
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes,
    PXBOX_FILE_NETWORK_OPEN_INFORMATION FileInformation);

NTSTATUS __stdcall xbox_NtQueryDirectoryFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, PVOID FileInformation, ULONG Length,
    XBOX_FILE_INFORMATION_CLASS FileInformationClass,
    PXBOX_ANSI_STRING FileName, BOOLEAN RestartScan);

NTSTATUS __stdcall xbox_NtFsControlFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, ULONG FsControlCode,
    PVOID InputBuffer, ULONG InputBufferLength,
    PVOID OutputBuffer, ULONG OutputBufferLength);

NTSTATUS __stdcall xbox_NtDeviceIoControlFile(
    HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    PXBOX_IO_STATUS_BLOCK IoStatusBlock, ULONG IoControlCode,
    PVOID InputBuffer, ULONG InputBufferLength,
    PVOID OutputBuffer, ULONG OutputBufferLength);

NTSTATUS __stdcall xbox_IoCreateFile(
    PHANDLE FileHandle, ACCESS_MASK DesiredAccess,
    PXBOX_OBJECT_ATTRIBUTES ObjectAttributes, PXBOX_IO_STATUS_BLOCK IoStatusBlock,
    PLARGE_INTEGER AllocationSize, ULONG FileAttributes, ULONG ShareAccess,
    ULONG Disposition, ULONG CreateOptions, ULONG Options);

NTSTATUS __stdcall xbox_NtOpenSymbolicLinkObject(PHANDLE LinkHandle, PXBOX_OBJECT_ATTRIBUTES ObjectAttributes);
NTSTATUS __stdcall xbox_NtQuerySymbolicLinkObject(HANDLE LinkHandle, PXBOX_ANSI_STRING LinkTarget, PULONG ReturnedLength);

/* ============================================================================
 * Threading (kernel_thread.c)
 * ============================================================================ */

NTSTATUS __stdcall xbox_PsCreateSystemThreadEx(
    PHANDLE ThreadHandle, ULONG ThreadExtraSize, ULONG KernelStackSize,
    ULONG TlsDataSize, PULONG ThreadId, PVOID StartContext1, PVOID StartContext2,
    BOOLEAN CreateSuspended, BOOLEAN DebugStack,
    PXBOX_SYSTEM_ROUTINE StartRoutine);

NTSTATUS __stdcall xbox_PsTerminateSystemThread(NTSTATUS ExitStatus);

NTSTATUS __stdcall xbox_KeDelayExecutionThread(KPROCESSOR_MODE WaitMode, BOOLEAN Alertable, PLARGE_INTEGER Interval);
LONG     __stdcall xbox_KeSetBasePriorityThread(PVOID Thread, LONG Increment);
LONG     __stdcall xbox_KeQueryBasePriorityThread(PVOID Thread);
/* Whether KeSetBasePriorityThread and KeQueryBasePriorityThread reach the
 * host thread (kernel_thread.c): only where a time-critical thread excludes
 * the others, native Windows with the guest threads pinned to one core and
 * no guest CPU lock, unless guest_priority says otherwise. The policy is
 * split out for the tests. */
int      xbox_GuestPriorityPolicy(long mode, int host_strict, int one_core,
                                  int guest_lock);
int      xbox_GuestPriorityOn(void);
void     xbox_GuestPriorityReloadConfig(void);
/* A point where a guest thread another thread suspended stops until it is
 * resumed (kernel_thread.c). Native Windows and Wine stop a suspended thread
 * wherever it is, so this does nothing there; the POSIX shim can only count
 * another thread's suspend, and the thread parks here instead. Call it only
 * where the thread holds no lock, guest or host: a title's idle spin. Under
 * the guest CPU lock (RECOMP_GUEST_LOCK) it does nothing, since the thread
 * holds the guest CPU there. Returns 1 when it parked. */
int      xbox_GuestSuspendPoint(void);
NTSTATUS __stdcall xbox_KeAlertThread(PVOID Thread, KPROCESSOR_MODE AlertMode);
NTSTATUS __stdcall xbox_NtYieldExecution(void);
NTSTATUS __stdcall xbox_NtDuplicateObject(HANDLE SourceHandle, PHANDLE TargetHandle, ULONG Options);

/* The title's threads share one host core, as they shared the console's one
 * CPU (kernel_thread.c). xbox_GuestCpuMask is the core as a mask, 0 when
 * RECOMP_GUEST_CPUS=all leaves them on every core; xbox_GuestThreadPin puts
 * the calling thread on it. xbox_log_thread_role calls it for the guest
 * roles, so that is where the set of guest threads is defined. */
DWORD_PTR xbox_GuestCpuMask(void);
void      xbox_GuestThreadPin(const char *role);

/* The guest CPU (kernel_guest_cpu.c, RECOMP_GUEST_LOCK=1): one guest thread
 * runs guest code at a time, as on the console. A guest thread joins before
 * its first guest instruction and parts at its end; the kernel thunk
 * dispatch releases it for the length of every kernel call and takes it
 * back (a call that returns at once switches nobody; one past the thread's
 * quantum, a yield or a blocking call hands over); a lowered spin-wait's
 * pass yields it to a waiting guest thread; a bridge that runs guest code on
 * a guest thread takes it around the call. ISRs and DPCs never take it.
 * Off, every call is a no-op. */
enum {
    XBOX_GUEST_CPU_KERNEL,      /* released at a kernel call: where = ordinal */
    XBOX_GUEST_CPU_SPIN,        /* a lowered loop's pass: where = its VA */
    XBOX_GUEST_CPU_CALLBACK,    /* the end of a bridge-run guest routine */
    XBOX_GUEST_CPU_HOST,        /* a host wait outside a kernel call (a replaced XDK routine): where = its VA */
    XBOX_GUEST_CPU_PREEMPT,     /* a loop back edge past the quantum with a waiter (RECOMP_BACK_EDGE): where = the jump's VA */
    XBOX_GUEST_CPU_EXIT         /* the thread ended */
};
int      xbox_GuestCpuOn(void);
void     xbox_GuestCpuReloadConfig(void);       /* tests, after recomp_env_set */
void     xbox_GuestCpuJoin(void);
void     xbox_GuestCpuPart(void);
int      xbox_GuestCpuHeld(void);
int      xbox_GuestCpuIsGuestThread(void);
int      xbox_GuestCpuRelease(int kind, uint32_t where);   /* 1 if it was held */
void     xbox_GuestCpuAcquire(void);
void     xbox_GuestCpuBlocked(void);   /* a bridge blocks inside a non-blocking ordinal */
int      xbox_GuestCpuYield(uint32_t va);   /* 1: handed over */
void     xbox_GuestCpuPreempt(uint32_t va); /* RECOMP_BACK_EDGE with the flag set */
int      xbox_GuestCpuOrdinalIsWait(uint32_t ordinal); /* a wait, sleep or suspend (the reset probe) */
int      xbox_GuestCpuEnterCallback(void);      /* 1 when it took the CPU */
void     xbox_GuestCpuLeaveCallback(int took);
unsigned long xbox_GuestCpuOwner(void);         /* the holder's tid, 0 when free */
int      xbox_GuestCpuWaiting(void);            /* threads queued for it */
/* Read by RECOMP_SPIN_WAIT: guest threads blocked waiting for the CPU. */
extern volatile int g_xbox_guest_cpu_waiters;
/* Read by RECOMP_BACK_EDGE: a waiter has waited its quantum; the holder
 * hands over at its next loop back edge. Only ever accessed atomically: a
 * relaxed load in lifted code (templates/runtime/recomp_types.h), the
 * Interlocked calls here. */
extern int32_t g_xbox_guest_cpu_preempt;
typedef struct {
    long turns;         /* turns ended by a hand-off or by another thread taking the CPU */
    long releases;      /* kernel calls that let go (soft) */
    long switches;      /* of those, ones a waiter took the CPU at */
    long waits, yields;
    long preempts;      /* turns ended at a loop back edge (RECOMP_BACK_EDGE) */
    long max_turn_us, max_wait_us;
    int max_turn_kind;                  /* XBOX_GUEST_CPU_* */
    uint32_t max_turn_where;
    long refused;       /* guest_sched: hand-offs a holder kept for its priority */
} XboxGuestCpuStats;
void     xbox_GuestCpuStatsGet(XboxGuestCpuStats *out, int reset);
void     xbox_GuestCpuReport(void);             /* under the [PACING] summary */

/* Guest priorities on the guest CPU (kernel_guest_cpu.c, guest_sched=1 with
 * the lock on and guest_priority not 0): the console's scheduler ran the
 * highest-priority ready thread, and titles lock by priority (CRI ADX). The
 * guest CPU keeps each guest thread's base priority and suspend count by
 * its thread object's VA, hands over to the highest-priority waiter, and
 * a holder that outranks every waiter keeps the CPU. The bridges route
 * KeSetBasePriorityThread, KeQueryBasePriorityThread and the suspend and
 * resume of another guest thread here; off, every call is a no-op and the
 * guest CPU is the FIFO above. */
int      xbox_GuestSchedOn(void);
void     xbox_GuestSchedThreadNew(uint32_t obj);    /* thobj_alloc: base 0, running */
void     xbox_GuestSchedThreadGone(uint32_t obj);   /* the object is freed */
void     xbox_GuestSchedBind(uint32_t obj);         /* the calling thread is obj */
LONG     xbox_GuestSchedSetBase(uint32_t obj, LONG increment);   /* the previous increment */
LONG     xbox_GuestSchedQueryBase(uint32_t obj);
/* delta +1 suspends, -1 resumes; *prev gets the previous count. 0 when the
 * guest CPU does not count it (off, or a resume of a thread whose count is
 * 0, which goes to the host). A thread created suspended is counted here:
 * the guest CPU holds it at its join until the resume. */
int      xbox_GuestSchedSuspend(uint32_t obj, int delta, ULONG *prev);
/* The ctests: widen the 2 ms soft window and the 4 s valve (0 = default),
 * and read how often the valve fired in the run. */
void     xbox_GuestSchedTestWindows(uint64_t soft_ns, uint64_t valve_ns);
long     xbox_GuestSchedValves(void);
/* The run's wakes of guest CPU waiters (one per hand-off): signals
 * sent, wakes that found the CPU not the waiter's, and priority changes or
 * suspends that changed no turn and woke nobody. For the ctests. */
void     xbox_GuestCpuWakeStats(long *sent, long *vain, long *kept);
/* The ctests: a waiter's own look at a free CPU every ms (0 = the 2 ms
 * default); a long one makes a lost wake a hang. */
void     xbox_GuestCpuTestPoll(DWORD ms);

/* The deterministic guest scheduler (kernel_guest_det.c): with the virtual
 * clock (RECOMP_DEBUG=deterministic) and the guest CPU lock on, the guest
 * CPU is a token passed round the guest threads in ring-slot order (the
 * creator takes the slot under the token, so the order is the same every
 * run; an ended thread's slot is reused, so it is not creation order). The
 * holder keeps it through every kernel call that does not block; waits,
 * delays, contended critical sections, self-suspends and lowered spin
 * passes give it up; when every runnable thread is idle the devices catch
 * up, and when they had nothing to do the clock steps one vblank (the
 * timer thread's pass). The device threads run a pass only when granted
 * one. Off, nothing here is called. */
#define XBOX_GUEST_DET 1         /* for game code built against older trees */
#include "guest_det_device.h"
typedef int (*XboxDetCheck)(void *ctx);         /* 1: the wait is satisfied */
void     xbox_GuestDetArm(void);                /* at the first guest join */
int      xbox_GuestDetThread(void);             /* the caller is in the ring */
void     xbox_GuestDetThreadNew(uint32_t obj);  /* the creator, at spawn */
void     xbox_GuestDetThreadDrop(uint32_t obj); /* the spawn failed */
void     xbox_GuestDetBind(uint32_t obj);
void     xbox_GuestDetJoin(void);
void     xbox_GuestDetPart(void);
int      xbox_GuestDetSuspend(uint32_t obj, int delta, ULONG *prev);
int      xbox_GuestDetSuspendSelf(ULONG *prev);
/* 1 when check said so, 0 when the virtual due time (0: none) came first.
 * site names the give-up for the idle count and the watchdog. */
int      xbox_GuestDetBlock(XboxDetCheck check, void *ctx, uint64_t due,
                            uint32_t site);
void     xbox_GuestDetYield(uint32_t site);
void     xbox_GuestDetBackEdge(uint32_t va, int at_dispatch);
/* The give-up sites of the kernel calls that block or yield in the ring:
 * their kernel ordinals. A critical section passes its address, a lowered
 * spin-wait its loop's address. */
#define DET_SITE_DELAY      99u     /* KeDelayExecutionThread */
#define DET_SITE_SUSPEND    231u    /* NtSuspendThread (self) */
#define DET_SITE_WAIT_ONE   233u    /* NtWaitForSingleObject(Ex) */
#define DET_SITE_WAIT_MANY  235u    /* NtWaitForMultipleObjectsEx */
#define DET_SITE_YIELD      238u    /* NtYieldExecution */
/* The back-edge quantum's idle test (D24): nonzero when a quantum that ran
 * out at va ends an idle turn. 1 (still): va's last quantum end left the
 * guest registers (eax, ecx, edx, ebx, esi, edi, esp) as they are now. 2
 * (counting): quanta have ended at va DET_EDGE_MOVED times with them
 * moving, and the clock has not stepped since (step, the caller's step
 * count, is still the one of the DET_EDGE_MOVED-th); past that step its
 * moving visits are busy (0) again. The thread remembers its last
 * DET_EDGE_SITES edge sites, so a poll whose quanta alternate between
 * nested loops (a delay call inside a wait) keeps each loop's record. e is
 * the thread's state, zeroed at start, at the thread's join and when it
 * gives its turn up in a kernel wait (a wait satisfied at once keeps it).
 * busy and bound_at belong to the back edge's bound (DET_EDGE_BUSY quanta
 * with no still verdict and no wait that gave the turn up,
 * xbox_GuestDetBackEdge). The bound limits one thread's busy run; it is
 * not a ring-wide guarantee that the clock steps. */
#define DET_EDGE_MOVED 64u
#define DET_EDGE_SITES 4u
#define DET_EDGE_BUSY  (DET_EDGE_MOVED * DET_EDGE_SITES)
typedef struct {
    struct {
        uint32_t site;
        uint32_t regs[7];
        unsigned moved;
        long stuck_at;      /* the step count when moved reached DET_EDGE_MOVED */
        uint64_t used;      /* e->tick at its last quantum end; 0: empty */
    } at[DET_EDGE_SITES];
    uint64_t tick;          /* quantum ends seen: the LRU clock (no wrap) */
    unsigned busy;          /* quanta in a row with no still verdict */
    long bound_at;          /* the step count when busy reached the bound */
} XboxDetEdge;
int      xbox_GuestDetEdgeIdle(XboxDetEdge *e, uint32_t va, const uint32_t regs[7],
                               long step);
/* Wait for the virtual vblank count to leave seen; 0 when the caller is not
 * in the ring (do the host wait). */
int      xbox_GuestDetWaitVblank(uint64_t seen, uint32_t site);
void     xbox_GuestDetStats(long *steps, long *catchups, long *passes);
/* det_trace inside the det_snap window: one K line per kernel call. */
void     xbox_GuestDetTraceCall(uint32_t ordinal, uint32_t caller, uint32_t ret);
void     xbox_GuestDetTestReset(int on);        /* ctests */
/* ctests: the spin path on any host; returns the spins that ended with a
 * hit since the last call. */
long     xbox_GuestDetTestSpin(unsigned us, int spinners);
/* ctests: what det_affinity / det_spin come to for made-up host values. */
void     xbox_GuestDetTestSched(const char *affinity, long spin_us, DWORD_PTR guest,
                                DWORD_PTR proc, int can_pin, int can_spin,
                                DWORD_PTR *aff, unsigned long long *spin_ns);
/* det_affinity=auto's CPU out of a process mask: one logical CPU from cpu 2
 * up (kernel_guest_det.c); 0 for a one-CPU or empty mask. */
DWORD_PTR xbox_GuestDetCpuPick(DWORD_PTR proc);

/* ============================================================================
 * Synchronization (kernel_sync.c)
 * ============================================================================ */

NTSTATUS __stdcall xbox_NtCreateEvent(PHANDLE EventHandle, PXBOX_OBJECT_ATTRIBUTES ObjectAttributes, ULONG EventType, BOOLEAN InitialState);
NTSTATUS __stdcall xbox_NtSetEvent(HANDLE EventHandle, PLONG PreviousState);
NTSTATUS __stdcall xbox_NtCreateSemaphore(PHANDLE SemaphoreHandle, PXBOX_OBJECT_ATTRIBUTES ObjectAttributes, LONG InitialCount, LONG MaximumCount);
NTSTATUS __stdcall xbox_NtReleaseSemaphore(HANDLE SemaphoreHandle, LONG ReleaseCount, PLONG PreviousCount);
NTSTATUS __stdcall xbox_NtWaitForSingleObject(HANDLE Handle, BOOLEAN Alertable, PLARGE_INTEGER Timeout);
NTSTATUS __stdcall xbox_NtWaitForSingleObjectEx(HANDLE Handle, KPROCESSOR_MODE WaitMode, BOOLEAN Alertable, PLARGE_INTEGER Timeout);
NTSTATUS __stdcall xbox_NtWaitForMultipleObjectsEx(ULONG Count, HANDLE Handles[], ULONG WaitType, BOOLEAN Alertable, PLARGE_INTEGER Timeout);
NTSTATUS __stdcall xbox_NtSuspendThread(HANDLE ThreadHandle, PULONG PreviousSuspendCount);
NTSTATUS __stdcall xbox_NtResumeThread(HANDLE ThreadHandle, PULONG PreviousSuspendCount);
NTSTATUS __stdcall xbox_NtClearEvent(HANDLE EventHandle);
NTSTATUS __stdcall xbox_NtCreateMutant(PHANDLE MutantHandle, PXBOX_OBJECT_ATTRIBUTES ObjectAttributes, BOOLEAN InitialOwner);
NTSTATUS __stdcall xbox_NtReleaseMutant(HANDLE MutantHandle, PLONG PreviousCount);

LONG     __stdcall xbox_KeSetEvent(PVOID Event, LONG Increment, BOOLEAN Wait);
NTSTATUS __stdcall xbox_KeWaitForSingleObject(PVOID Object, ULONG WaitReason, KPROCESSOR_MODE WaitMode, BOOLEAN Alertable, PLARGE_INTEGER Timeout);
NTSTATUS __stdcall xbox_KeWaitForMultipleObjects(ULONG Count, PVOID Objects[], ULONG WaitType, ULONG WaitReason, KPROCESSOR_MODE WaitMode, BOOLEAN Alertable, PLARGE_INTEGER Timeout, PVOID WaitBlockArray);

BOOLEAN  __stdcall xbox_KeCancelTimer(PXBOX_KTIMER Timer);
BOOLEAN  __stdcall xbox_KeSetTimer(PXBOX_KTIMER Timer, LARGE_INTEGER DueTime, PXBOX_KDPC Dpc);
BOOLEAN  __stdcall xbox_KeSetTimerEx(PXBOX_KTIMER Timer, LARGE_INTEGER DueTime, LONG Period, PXBOX_KDPC Dpc);
VOID     __stdcall xbox_KeInitializeTimerEx(PXBOX_KTIMER Timer, XBOX_TIMER_TYPE Type);

VOID     __stdcall xbox_KeInitializeDpc(PXBOX_KDPC Dpc, PKDEFERRED_ROUTINE DeferredRoutine, PVOID DeferredContext);
BOOLEAN  __stdcall xbox_KeInsertQueueDpc(PXBOX_KDPC Dpc, PVOID SystemArgument1, PVOID SystemArgument2);
BOOLEAN  __stdcall xbox_KeRemoveQueueDpc(PXBOX_KDPC Dpc);

BOOLEAN  __stdcall xbox_KeSynchronizeExecution(PXBOX_KINTERRUPT Interrupt, PVOID SynchronizeRoutine, PVOID SynchronizeContext);

/* ============================================================================
 * HAL & Hardware (kernel_hal.c)
 * ============================================================================ */

VOID    __stdcall xbox_HalReadWritePCISpace(ULONG BusNumber, ULONG SlotNumber, ULONG RegisterNumber, PVOID Buffer, ULONG Length, BOOLEAN WritePCISpace);
VOID    __stdcall xbox_HalReturnToFirmware(ULONG Routine);
ULONG   __stdcall xbox_HalReadSMCTrayState(PULONG TrayState, PULONG TrayStateChangeCount);
VOID    __stdcall xbox_HalClearSoftwareInterrupt(KIRQL RequestIrql);
VOID    __stdcall xbox_HalRequestSoftwareInterrupt(KIRQL RequestIrql);
VOID    __stdcall xbox_HalDisableSystemInterrupt(ULONG BusInterruptLevel, KIRQL Irql);
ULONG   __stdcall xbox_HalGetInterruptVector(ULONG BusInterruptLevel, PKIRQL Irql);
VOID    __stdcall xbox_HalInitiateShutdown(void);
BOOLEAN __stdcall xbox_HalIsResetOrShutdownPending(void);

KIRQL   __fastcall xbox_KfRaiseIrql(KIRQL NewIrql);
/* Non-zero while any thread holds IRQL at or above DISPATCH_LEVEL.
 * Device models ask before delivering an interrupt; raising IRQL masks the
 * line for the whole processor on hardware, not just for one thread. */
int     xbox_IrqlBlocksInterrupts(void);
int     xbox_IrqlRaisedCount(void);
int     xbox_IrqlEnterInterrupt(int level);     /* around host-run ISRs and DPCs */
/* The one-CPU DISPATCH gate (kernel_hal.c), on under RECOMP_DISPATCH_GATE=1.
 * Off (the default) the entries below succeed and take nothing. */
int     xbox_DispatchGateOn(void);
int     xbox_DispatchGateTryEnter(void);       /* the one-CPU gate: ISR delivery */
void    xbox_DispatchGateEnter(void);
void    xbox_DispatchGateLeave(void);
void    xbox_IrqlLeaveInterrupt(int saved);
/* This thread is at DISPATCH_LEVEL or above, or holds the one-CPU gate. */
int     xbox_IrqlThisThreadBlocksDpcs(void);
/* This thread's IRQL (KPCR.Irql), for tests and reports. */
int     xbox_IrqlCurrent(void);

/* Device interrupts on the one-CPU gate holder (kernel_hal.c).
 *
 * A device model whose interrupt finds the gate held posts it; the holder
 * runs it on its own thread at its next safe point (a kernel call, a
 * spin-wait yield, the gate's release), never alongside. */
enum {
    XBOX_IRQ_VBLANK,
    XBOX_IRQ_APU,
    XBOX_IRQ_OHCI,
    XBOX_IRQ_NV2A_GR,   /* PGRAPH's notify, vector 3 like the vblank (run_ahead) */
    XBOX_IRQ_LINES
};
/* What xbox_IrqPost tells the device model to do. */
enum {
    XBOX_IRQ_POSTED   = 0,  /* left for the holder (or already run) */
    XBOX_IRQ_GATED    = 1,  /* the caller has the gate: deliver, then
                               xbox_DispatchGateLeave */
    XBOX_IRQ_UNGATED  = 2   /* deliver without the gate (RECOMP_IRQ_SAFE_FORCE,
                               or RECOMP_IRQ_SAFE_POINTS=0) */
};
/* 1 only with the gate on and RECOMP_IRQ_SAFE_POINTS not 0. 0: the models'
 * hold-off, keyed on the gate when it is on and on the raised-IRQL count
 * (xbox_IrqlBlocksInterrupts) when it is off. */
int     xbox_IrqSafePointsOn(void);
/* The routine the holder runs for a line: it finds the connected ISR and
 * calls it on g_esp (a worker stack the caller set up) at the device IRQL. */
void    xbox_IrqSetHandler(int line, void (*run)(void));
int     xbox_IrqPost(int line);
void    xbox_IrqSafePoint(void);
/* The [IRQ] summary line, once per 600 vblanks when anything was posted. */
void    xbox_IrqReport(void);
/* The thread holding the gate (0 when free), for the ungated-delivery logs. */
unsigned long xbox_DispatchGateOwner(void);
/* A model is about to run an ISR without the gate (RECOMP_IRQ_SAFE_POINTS=0,
 * or RECOMP_IRQ_SAFE_FORCE): one line naming the holder it runs beside (the
 * first 20 per line), and a count in the [IRQ] summary. */
void    xbox_IrqNoteUngated(int line);

/* DPCs queued by an interrupt (the queue in kernel_bridge.c). On the console
 * one runs when the processor drops below DISPATCH, before the interrupted
 * thread resumes; here a guest thread runs the queue on its raise to
 * DISPATCH and at its gate release (kernel_hal.c), and the timer thread
 * drains what no guest thread took, woken by KeInsertQueueDpc. */
int     xbox_DpcQueue(uint32_t dpc_va, uint32_t arg1, uint32_t arg2);
int     xbox_DpcPending(void);          /* an unlocked look */
int     xbox_DpcDrainHere(void);        /* the caller holds the gate; DPCs run */
/* The timer thread's drain: takes the gate only when it is free, never
 * waits; 1 when DPCs stayed queued on a busy gate. *ran counts what ran. */
int     xbox_DpcDrainTimer(int *ran);
void    xbox_DpcMarkGuestThread(void);  /* this thread runs guest code */
int     xbox_DpcIsGuestThread(void);    /* 1 after xbox_DpcMarkGuestThread here */
int     xbox_DpcOnRaise(void);  /* gate on and RECOMP_DPC_ON_RAISE not 0 */
int     xbox_DpcWakeOn(void);   /* RECOMP_DPC_WAKE=1: a queued DPC wakes the timer thread without the gate */

typedef struct {
    long posted[XBOX_IRQ_LINES];       /* posts that found the gate held */
    long on_holder[XBOX_IRQ_LINES];    /* run by the holder at a safe point */
    long second_try[XBOX_IRQ_LINES];   /* taken back by the poster's retry */
    long forced[XBOX_IRQ_LINES];       /* RECOMP_IRQ_SAFE_FORCE deliveries */
    long ungated[XBOX_IRQ_LINES];      /* run beside a holder (any mode) */
    long max_wait_us[XBOX_IRQ_LINES];  /* longest post-to-run wait */
    long wait_logs;                    /* holder-without-safe-point lines */
    long refused;                      /* safe points that could not run */
} XboxIrqStats;
void    xbox_IrqStatsGet(XboxIrqStats *out, int reset);
/* Tests: re-read RECOMP_DISPATCH_GATE, RECOMP_IRQ_SAFE_* and
 * RECOMP_DPC_ON_RAISE after changing the environment, and a
 * hook run between the poster's first try and its post (the lost-post
 * window). */
void    xbox_IrqReloadConfig(void);
void    xbox_IrqSetPostHook(void (*hook)(int line));
/* Tests: a hook run inside the lower that gives the gate back, after its
 * safe point and before the leave (the window the release point covers). */
void    xbox_IrqSetReleaseHook(void (*hook)(void));

/* Total crossings of the DISPATCH boundary, and who is holding it up.
 * A depth that is non-zero while this stops moving is stuck, not busy. */
int     xbox_IrqlTransitions(void);
void    xbox_IrqlDumpHolders(void);

#include "kernel_prof.h"            /* RECOMP_TRACE=dpc */
VOID    __fastcall xbox_KfLowerIrql(KIRQL NewIrql);
KIRQL   __stdcall xbox_KeRaiseIrqlToDpcLevel(void);

VOID    __stdcall xbox_KeStallExecutionProcessor(ULONG MicroSeconds);
LARGE_INTEGER __stdcall xbox_KeQueryPerformanceCounter(void);
LARGE_INTEGER __stdcall xbox_KeQueryPerformanceFrequency(void);
VOID    __stdcall xbox_KeQuerySystemTime(PLARGE_INTEGER CurrentTime);

NTSTATUS __stdcall xbox_KeSaveFloatingPointState(PVOID FloatingPointState);
NTSTATUS __stdcall xbox_KeRestoreFloatingPointState(PVOID FloatingPointState);

VOID    __stdcall xbox_KeBugCheck(ULONG BugCheckCode);
VOID    __stdcall xbox_KeBugCheckEx(ULONG BugCheckCode, ULONG_PTR Param1, ULONG_PTR Param2, ULONG_PTR Param3, ULONG_PTR Param4);

VOID    __stdcall xbox_KeInitializeInterrupt(PXBOX_KINTERRUPT Interrupt, PVOID ServiceRoutine, PVOID ServiceContext, ULONG Vector, KIRQL Irql, ULONG InterruptMode, BOOLEAN ShareVector);
BOOLEAN __stdcall xbox_KeConnectInterrupt(PXBOX_KINTERRUPT Interrupt);

/* KeTickCount - exported as a data pointer, not a function */
extern volatile ULONG xbox_KeTickCount;

/* ============================================================================
 * Xbox Identity & Stubs (kernel_xbox.c)
 * ============================================================================ */

extern XBOX_HARDWARE_INFO      xbox_HardwareInfo;
extern XBOX_KRNL_VERSION       xbox_KrnlVersion;

/* Override the reported kernel version (ordinal 324). */
void xbox_kernel_set_version(USHORT major, USHORT minor, USHORT build, USHORT qfe);
extern UCHAR                   xbox_EEPROMKey[16];
extern UCHAR                   xbox_HDKey[16];
extern UCHAR                   xbox_SignatureKey[16];
extern UCHAR                   xbox_LANKey[16];
extern UCHAR                   xbox_AlternateSignatureKeys[16][16];
extern XBOX_ANSI_STRING        xbox_XeImageFileName;
extern UCHAR                   xbox_XePublicKeyData[284];
extern XBOX_LAUNCH_DATA_PAGE*  xbox_LaunchDataPage;

NTSTATUS __stdcall xbox_XeLoadSection(PXBE_SECTION_HEADER Section);
NTSTATUS __stdcall xbox_XeUnloadSection(PXBE_SECTION_HEADER Section);

ULONG   __stdcall xbox_PhyGetLinkState(BOOLEAN Verify);
NTSTATUS __stdcall xbox_PhyInitialize(BOOLEAN ForceReset, PVOID Param2);

/* ============================================================================
 * Object Manager (kernel_ob.c)
 * ============================================================================ */

VOID    __fastcall xbox_ObfDereferenceObject(PVOID Object);
VOID    __fastcall xbox_ObfReferenceObject(PVOID Object);
NTSTATUS __stdcall xbox_ObReferenceObjectByHandle(HANDLE Handle, PVOID ObjectType, PVOID* Object);
NTSTATUS __stdcall xbox_ObReferenceObjectByName(PXBOX_ANSI_STRING ObjectName, ULONG Attributes, PVOID ObjectType, PVOID ParseContext, PVOID* Object);

extern PVOID xbox_PsThreadObjectType;
extern PVOID xbox_ExEventObjectType;

/* ============================================================================
 * I/O Manager (kernel_io.c)
 * ============================================================================ */

NTSTATUS __stdcall xbox_IoCreateDevice(PVOID DriverObject, ULONG DeviceExtensionSize, PXBOX_ANSI_STRING DeviceName, ULONG DeviceType, BOOLEAN Exclusive, PVOID* DeviceObject);
VOID     __stdcall xbox_IoDeleteDevice(PVOID DeviceObject);

extern PVOID xbox_IoDeviceObjectType;
extern PVOID xbox_IoCompletionObjectType;
extern PVOID xbox_IoFileObjectType;

VOID    __stdcall xbox_IoInitializeIrp(PVOID Irp, USHORT PacketSize, CCHAR StackSize);
VOID    __stdcall xbox_IoStartNextPacket(PVOID DeviceObject, BOOLEAN Cancelable);
VOID    __stdcall xbox_IoStartNextPacketByKey(PVOID DeviceObject, BOOLEAN Cancelable, ULONG Key);
VOID    __stdcall xbox_IoStartPacket(PVOID DeviceObject, PVOID Irp, PULONG Key, PVOID CancelFunction);
NTSTATUS __stdcall xbox_IoSetIoCompletion(PVOID IoCompletion, PVOID KeyContext, PVOID ApcContext, NTSTATUS IoStatus, ULONG_PTR IoStatusInformation);
VOID    __stdcall xbox_IoMarkIrpMustComplete(PVOID Irp);
NTSTATUS __stdcall xbox_IoSynchronousDeviceIoControlRequest(ULONG IoControlCode, PVOID DeviceObject, PVOID InputBuffer, ULONG InputBufferLength, PVOID OutputBuffer, ULONG OutputBufferLength, PULONG ReturnedOutputBufferLength, BOOLEAN InternalDeviceIoControl);
NTSTATUS __stdcall xbox_IoBuildDeviceIoControlRequest(ULONG IoControlCode, PVOID DeviceObject, PVOID InputBuffer, ULONG InputBufferLength, PVOID OutputBuffer, ULONG OutputBufferLength, BOOLEAN InternalDeviceIoControl, HANDLE Event, PXBOX_IO_STATUS_BLOCK IoStatusBlock);
NTSTATUS __stdcall xbox_IoSynchronousFsdRequest(ULONG MajorFunction, PVOID DeviceObject, PVOID Buffer, ULONG Length, PLARGE_INTEGER StartingOffset);
PVOID   __stdcall xbox_IoBuildSynchronousFsdRequest(ULONG MajorFunction, PVOID DeviceObject, PVOID Buffer, ULONG Length, PLARGE_INTEGER StartingOffset, HANDLE Event, PXBOX_IO_STATUS_BLOCK IoStatusBlock);
NTSTATUS __stdcall xbox_IoInvalidDeviceRequest(PVOID DeviceObject, PVOID Irp);

/* __fastcall on Xbox -- the 'f' suffix. Wrong convention corrupts the stack. */
NTSTATUS __fastcall xbox_IofCallDriver(PVOID DeviceObject, PVOID Irp);
VOID     __fastcall xbox_IofCompleteRequest(PVOID Irp, CCHAR PriorityBoost);

NTSTATUS __stdcall xbox_IoCreateSymbolicLink(PXBOX_ANSI_STRING SymbolicLinkName, PXBOX_ANSI_STRING DeviceName);
/* Target of a link registered by xbox_IoCreateSymbolicLink, or NULL.
 * Looked up by exact link name, e.g. "\\??\\Z:". */
const char* xbox_LookupSymbolicLink(const char* link);
NTSTATUS __stdcall xbox_IoDeleteSymbolicLink(PXBOX_ANSI_STRING SymbolicLinkName);

/* ============================================================================
 * Crypto (kernel_crypto.c)
 * ============================================================================ */

VOID    __stdcall xbox_XcSHAInit(PXBOX_SHA_CONTEXT ShaContext);
VOID    __stdcall xbox_XcSHAUpdate(PXBOX_SHA_CONTEXT ShaContext, const UCHAR* Input, ULONG InputLength);
VOID    __stdcall xbox_XcSHAFinal(PXBOX_SHA_CONTEXT ShaContext, UCHAR* Digest);

VOID    __stdcall xbox_XcRC4Key(PXBOX_RC4_CONTEXT Rc4Context, ULONG KeyLength, const UCHAR* Key);
VOID    __stdcall xbox_XcRC4Crypt(PXBOX_RC4_CONTEXT Rc4Context, ULONG Length, UCHAR* Data);

VOID    __stdcall xbox_XcHMAC(const UCHAR* Key, ULONG KeyLength, const UCHAR* Data1, ULONG Data1Length, const UCHAR* Data2, ULONG Data2Length, UCHAR* Digest);

ULONG   __stdcall xbox_XcPKGetKeyLen(PVOID PublicKey);
ULONG   __stdcall xbox_XcPKDecPrivate(PVOID PrivateKey, PVOID Input, PVOID Output);
ULONG   __stdcall xbox_XcPKEncPublic(PVOID PublicKey, PVOID Input, PVOID Output);
BOOLEAN __stdcall xbox_XcVerifyPKCS1Signature(PVOID Hash, PVOID PublicKey, PVOID Signature);
ULONG   __stdcall xbox_XcModExp(PULONG Result, PULONG Base, PULONG Exponent, PULONG Modulus, ULONG ModulusLength);

VOID    __stdcall xbox_XcDESKeyParity(PUCHAR Key, ULONG KeyLength);
VOID    __stdcall xbox_XcKeyTable(ULONG CipherSelect, PVOID KeyTable, const UCHAR* Key);
VOID    __stdcall xbox_XcBlockCrypt(ULONG CipherSelect, PVOID Output, PVOID Input, PVOID KeyTable, ULONG Operation);
VOID    __stdcall xbox_XcBlockCryptCBC(ULONG CipherSelect, ULONG OutputLength, PVOID Output, PVOID Input, PVOID KeyTable, ULONG Operation, PVOID FeedbackVector);
VOID    __stdcall xbox_XcCryptService(ULONG Operation, PVOID Param);
VOID    __stdcall xbox_XcUpdateCrypto(PVOID Param1, PVOID Param2);

/* ============================================================================
 * Miscellaneous stubs
 * ============================================================================ */

VOID    __stdcall xbox_WRITE_PORT_BUFFER_ULONG(PULONG Port, PULONG Buffer, ULONG Count);
VOID    __stdcall xbox_WRITE_PORT_BUFFER_USHORT(PUSHORT Port, PUSHORT Buffer, ULONG Count);
NTSTATUS __stdcall xbox_NtSetSystemTime(PLARGE_INTEGER SystemTime, PLARGE_INTEGER PreviousTime);

/* Display / AV - handled by D3D layer but declared here for thunk table */
ULONG   __stdcall xbox_AvGetSavedDataAddress(void);
VOID    __stdcall xbox_AvSendTVEncoderOption(PVOID RegisterBase, ULONG Option, ULONG Param, PULONG Result);
VOID    __stdcall xbox_AvSetSavedDataAddress(ULONG Address);
VOID    __stdcall xbox_AvSetDisplayMode(PVOID RegisterBase, ULONG Step, ULONG Mode, ULONG Format, ULONG Pitch, ULONG FrameBuffer);
/* The frame an AV mode word scans out: *w x *h from the word's timing byte,
 * 1 when it is known, 0 (and 0x0) when it is not. Not a kernel export. */
int xbox_AvModeSize(ULONG Mode, ULONG *w, ULONG *h);

/* SMBus (HalReadSMBusValue / HalWriteSMBusValue) */
NTSTATUS __stdcall xbox_HalReadSMBusValue(UCHAR SlaveAddress, UCHAR CommandCode, BOOLEAN ReadWordValue, PULONG DataValue);
NTSTATUS __stdcall xbox_HalWriteSMBusValue(UCHAR SlaveAddress, UCHAR CommandCode, BOOLEAN WriteWordValue, ULONG DataValue);

VOID    __stdcall xbox_HalRegisterShutdownNotification(PVOID ShutdownRegistration, BOOLEAN Register);
VOID       __stdcall xbox_DbgBreakPoint(void);
ULONGLONG  __stdcall xbox_KeQueryInterruptTime(void);
BOOLEAN __stdcall xbox_KeDisconnectInterrupt(PXBOX_KINTERRUPT Interrupt);

/* HAL data exports -- ordinals 40/41/42 and 356/357 are variables, not calls. */
extern ULONG            xbox_HalDiskCachePartitionCount;
extern XBOX_ANSI_STRING xbox_HalDiskModelNumber;
extern XBOX_ANSI_STRING xbox_HalDiskSerialNumber;
extern ULONG            xbox_HalBootSMCVideoMode;
extern PVOID            xbox_IdexChannelObject;

/* EEPROM / Non-Volatile Settings */
NTSTATUS __stdcall xbox_ExQueryNonVolatileSetting(ULONG ValueIndex, PULONG Type, PVOID Value, ULONG ValueLength, PULONG ResultLength);
NTSTATUS __stdcall xbox_ExSaveNonVolatileSetting(ULONG ValueIndex, ULONG Type, PVOID Value, ULONG ValueLength);

/* ---- AV Pack types (returned by AvSendTVEncoderOption) ---- */
#define AV_PACK_NONE            0x00
#define AV_PACK_STANDARD        0x01
#define AV_PACK_RFU             0x02
#define AV_PACK_SCART           0x03
#define AV_PACK_HDTV            0x04
#define AV_PACK_VGA             0x05
#define AV_PACK_SVIDEO          0x06

/* ---- Video standard, the second byte of the AVPACK query result ----
 *
 * AvSendTVEncoderOption(AV_OPTION_QUERY_AVPACK) does not return the pack type
 * alone: D3D reads the same word for the pack (0x000000FF), the video standard
 * (0x0000FF00) and the refresh rate (0x00C00000), and its mode table is keyed
 * on all three. Returning a bare pack byte leaves the standard as 0, which
 * matches no row in that table and fails device creation. */
#define AV_STANDARD_NTSC_M      0x01
#define AV_STANDARD_NTSC_J      0x02
#define AV_STANDARD_PAL_I       0x03
#define AV_STANDARD_SHIFT       8
#define AV_REFRESH_60Hz         0x00400000
#define AV_REFRESH_50Hz         0x00800000

/* ---- AV option codes for AvSendTVEncoderOption ---- */
#define AV_OPTION_QUERY_MODE            0x01
#define AV_OPTION_SET_MODE              0x02
#define AV_OPTION_QUERY_AVPACK          0x06
#define AV_OPTION_QUERY_ENCODER_TYPE    0x08
#define AV_OPTION_QUERY_AV_CAPABILITIES 0x09
#define AV_OPTION_BLANK_SCREEN          0x0A
#define AV_OPTION_MACROVISION_MODE      0x0C
#define AV_OPTION_FLICKER_FILTER        0x0B
#define AV_OPTION_ZERO_MODE             0x0D
#define AV_OPTION_QUERY_MODE_CAPS       0x0E

/* ---- AV flags (for capabilities / display mode) ---- */
#define AV_FLAGS_HDTV_480i      0x00000001
#define AV_FLAGS_HDTV_480p      0x00000002
#define AV_FLAGS_HDTV_720p      0x00000004
#define AV_FLAGS_HDTV_1080i     0x00000008
#define AV_FLAGS_WIDESCREEN     0x00000010
#define AV_FLAGS_LETTERBOX      0x00000020
#define AV_FLAGS_60Hz           0x00000040
#define AV_FLAGS_50Hz           0x00000080
#define AV_FLAGS_INTERLACED     0x00000100

/* ---- SMBus slave addresses ---- */
#define SMC_SLAVE_ADDRESS       0x20    /* System Management Controller */
#define EEPROM_SLAVE_ADDRESS    0xA8    /* EEPROM */
#define TEMP_SLAVE_ADDRESS      0x98    /* Temperature sensor (ADM1032) */
#define ENCODER_SLAVE_ADDRESS   0xD4    /* TV encoder (Conexant/Focus) */

/* ---- SMC command codes ---- */
#define SMC_CMD_FIRMWARE_VER    0x01    /* SMC firmware version */
#define SMC_CMD_TRAY_STATE      0x03    /* DVD tray state */
#define SMC_CMD_AV_PACK         0x04    /* AV pack type */
#define SMC_CMD_CPU_TEMP        0x09    /* CPU temperature */
#define SMC_CMD_MB_TEMP         0x0A    /* Motherboard temperature */
#define SMC_CMD_FAN_SPEED       0x10    /* Fan speed */
#define SMC_CMD_INTERRUPT_REASON 0x11   /* Interrupt reason */
#define SMC_CMD_ERROR_CODE      0x0E    /* System error code */
#define SMC_CMD_POWER_FAN_MODE  0x05    /* Power/fan mode */
#define SMC_CMD_LED_OVERRIDE    0x07    /* LED override */
#define SMC_CMD_LED_STATES      0x08    /* LED states */
#define SMC_CMD_SCRATCH         0x1B    /* Scratch register */

/* ---- EEPROM non-volatile setting indices ----
 *
 * XC_VALUE_INDEX, as the kernel numbers them. The block from TIMEZONE_BIAS
 * through the parental-control entries used to be listed one higher than it
 * actually is, while ONLINE_IP_ADDRESS onward were already right - so a title
 * asking for 0x0A (parental control: games) was answered with XC_AUDIO's
 * flags. Halo compares its XBE certificate's GameRatings against that value
 * and boots to the dashboard when it loses the comparison, which it always
 * did against 0x00010001.
 */
#define XC_TIMEZONE_BIAS          0x00
#define XC_TZ_STD_NAME            0x01
#define XC_TZ_DLT_NAME            0x02
#define XC_TZ_STD_DATE            0x03
#define XC_TZ_DLT_DATE            0x04
#define XC_TZ_STD_BIAS            0x05
#define XC_TZ_DLT_BIAS            0x06
#define XC_LANGUAGE               0x07
#define XC_VIDEO                  0x08
#define XC_AUDIO                  0x09
#define XC_P_CONTROL_GAMES        0x0A
#define XC_P_CONTROL_PASSWORD     0x0B
#define XC_P_CONTROL_MOVIES       0x0C
#define XC_ONLINE_IP_ADDRESS      0x0D
#define XC_ONLINE_DNS_ADDRESS     0x0E
#define XC_ONLINE_DEFAULT_GATEWAY 0x0F
#define XC_ONLINE_SUBNET_MASK     0x10
#define XC_MISC                   0x11
#define XC_DVD_REGION             0x12
#define XC_MAX_OS                 0xFF

/* Older spellings kept so existing call sites still build. */
#define XC_PARENTAL_CONTROL       XC_P_CONTROL_GAMES
#define XC_PARENTAL_PASSWORD      XC_P_CONTROL_PASSWORD

/* Video flags in XC_VIDEO: raw EEPROM bits in the high half-word (XAPI reads raw >> 16 & 0x5F). */
#define XC_VIDEO_FLAGS_WIDESCREEN   0x00010000
#define XC_VIDEO_FLAGS_HDTV_720p    0x00020000
#define XC_VIDEO_FLAGS_HDTV_1080i   0x00040000
#define XC_VIDEO_FLAGS_HDTV_480p    0x00080000
#define XC_VIDEO_FLAGS_LETTERBOX    0x00100000
#define XC_VIDEO_FLAGS_60Hz         0x00400000

/* Unknown ordinals - stub */
VOID    __stdcall xbox_Unknown_8(void);
VOID    __stdcall xbox_Unknown_23(void);
VOID    __stdcall xbox_Unknown_42(void);

/* ============================================================================
 * Debug/Logging
 * ============================================================================ */

/* Log levels */
#define XBOX_LOG_ERROR   0
#define XBOX_LOG_WARN    1
#define XBOX_LOG_INFO    2
#define XBOX_LOG_DEBUG   3
#define XBOX_LOG_TRACE   4

void xbox_log(int level, const char* subsystem, const char* fmt, ...);

#ifdef _DEBUG
#define XBOX_TRACE(subsystem, fmt, ...) xbox_log(XBOX_LOG_TRACE, subsystem, fmt, ##__VA_ARGS__)
#else
#define XBOX_TRACE(subsystem, fmt, ...) ((void)0)
#endif

#define XBOX_LOG_FILE    "FILE"
#define XBOX_LOG_MEM     "MEM"
#define XBOX_LOG_THREAD  "THREAD"
#define XBOX_LOG_SYNC    "SYNC"
#define XBOX_LOG_HAL     "HAL"
#define XBOX_LOG_RTL     "RTL"
#define XBOX_LOG_POOL    "POOL"
#define XBOX_LOG_IO      "IO"
#define XBOX_LOG_OB      "OB"
#define XBOX_LOG_CRYPTO  "CRYPTO"
#define XBOX_LOG_XBOX    "XBOX"
#define XBOX_LOG_THUNK   "THUNK"
#define XBOX_LOG_PATH    "PATH"

/* One "[THREAD] tid=.. role=.." line per host thread, so a tid in top -H or
 * Process Explorer maps to a role. routine is the guest start address, or 0.
 * xbox_log_ms is the ms clock shared by the [NV2A] and [GPU] flip lines. */
void xbox_log_thread_role(const char *role, uint32_t routine);
unsigned long xbox_log_ms(void);

/* Called after every NtCreateFile with the guest's path and the NTSTATUS, when
 * set. The title-side code that wants to react to a file open (a scripted
 * pad waiting for a movie, say) installs it before the game starts. */
extern void (*xbox_FileOpenHook)(const char *guest_path, uint32_t status);

/* Vblanks the runtime has raised since start (0 while RECOMP_VBLANK is off):
 * the clock a held flip waits on (nv2a_flip_hold.h). Interlaced output shows
 * one field per vblank, so its low bit is the field parity that the field pin
 * (port 0x80C0) reports. */
uint32_t xbox_VblankCount(void);

/* Host time (xbox_HostNowNs) of the last vblank raised more than
 * XBOX_VBLANK_BEHIND_NS after its edge, 0 for none: the clock catching up
 * one vblank per millisecond after a host stall. The flip hold reads it to
 * tell a walk the stall made late from one in its usual window. */
#define XBOX_VBLANK_BEHIND_NS 4000000ull
uint64_t xbox_VblankBehindNs(void);
/* For the pacing trace: the vblanks stamped behind, and the latest any
 * vblank was raised after its edge, since the last call (then reset). */
void xbox_VblankBehindTake(uint32_t *behind, uint64_t *late_max_ns);

/* One vblank's acknowledgement (kernel_bridge.c, the vblank-ack thread):
 * waits for the DPC's write of the PCRTC_INTR_0 vblank bit and clears it and
 * PMC_INTR_0's PCRTC bit. Yields for 2 ms, then waits on `rearm` in 1 ms
 * steps, and past a second in 16 ms ones, for as long as the PMC bit is up.
 * While *tick_busy is set the PCRTC bit is a vblank being raised, not an
 * ack, and is left. late_ms is how late a late ack came. Not static so
 * tests/vblank_ack can drive it against plain words. */
enum { XBOX_VBL_ACK_ON_TIME, XBOX_VBL_ACK_LATE, XBOX_VBL_ACK_REARMED,
       XBOX_VBL_ACK_NONE };
int xbox_VblankAckWait(volatile uint32_t *pcrtc_intr, volatile uint32_t *pmc_intr,
                       volatile LONG *tick_busy, HANDLE rearm, long *late_ms);
/* One vblank's status bits (kernel_bridge.c, kernel_vblank_raise): latches
 * PMC_INTR_0's PCRTC bit and returns whether the NV2A's interrupt line goes
 * up. With PMC_INTR_EN_0 at 0 (the XDK ISR's mask while its DPC is queued or
 * running) it stays down: 0, PCRTC_INTR_0 and *tick_busy are left, and no
 * ISR is to be posted. Otherwise 1, with PCRTC_INTR_0's bit and *tick_busy
 * set for the ISR. Not static so tests/vblank_ack can drive it. */
int xbox_VblankRaiseBits(volatile uint32_t *pcrtc_intr, volatile uint32_t *pmc_intr,
                         volatile uint32_t *pmc_intr_en, volatile LONG *tick_busy);
/* The bits half of arming the vblank ack watch (kernel_bridge.c): with
 * `raised` (this tick set PCRTC_INTR_0's vblank bit for the ISR) the bit is
 * cleared, then *tick_busy is dropped. A masked tick passes 0: it set no
 * PCRTC bit, so one that is up is the DPC's ack, and it is left for the
 * watch. Not static so tests/vblank_ack can drive it. */
void xbox_VblankArmBits(volatile uint32_t *pcrtc_intr, volatile LONG *tick_busy,
                        int raised);
/* Whether the nv2a-ack thread should leave PMC_INTR_0's PCRTC bit and
 * PCRTC_INTR_0's vblank bit to the vblank-ack thread: it runs, and an ack
 * has come (or a vblank is being raised) within the last second. */
int xbox_VblankAckHeld(void);

/* x86 port I/O for lifted `in`/`out` (kernel_hal.c); width is 1, 2 or 4.
 * Also declared in templates/runtime/recomp_types.h for generated code. */
uint32_t xbox_PortIn(uint32_t port, int width);
void     xbox_PortOut(uint32_t port, uint32_t value, int width);

/* cpuid for lifted code (kernel_hal.c): the Xbox's Pentium III. Also declared
 * in templates/runtime/recomp_types.h for generated code. */
void xbox_Cpuid(uint32_t leaf, uint32_t subleaf, uint32_t out[4]);
/* RECOMP_VBLANK's mode (kernel_bridge.c): off when unset; the tick v0.14.0
 * had when set; the 60 Hz schedule with the vblank-ack thread when it is
 * "paced" or paced_wanted (the gate or the flip hold is on). Pure,
 * for tests/vblank_ack. */
enum { XBOX_VBLANK_OFF, XBOX_VBLANK_TICK, XBOX_VBLANK_PACED };
int xbox_VblankMode(const char *env, int paced_wanted);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_KERNEL_H */
