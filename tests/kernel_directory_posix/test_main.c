/* A game-free test of the actual POSIX file/path/handle implementations.
 * Explicit checks execute in Release, including when NDEBUG is defined. */
#define _GNU_SOURCE
#include "kernel.h"
#include "guest_det_device.h"
#include "file_read_filter.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/stat.h>
#include <fcntl.h>

/* Logging is orthogonal to file/search behavior; no title or runtime init. */
void xbox_log(int level, const char *subsystem, const char *fmt, ...)
{ (void)level; (void)subsystem; (void)fmt; }

/* This fixture creates no symbolic links; normal device-path translation is real. */
const char *xbox_LookupSymbolicLink(const char *link)
{ (void)link; return NULL; }

/* The deterministic scheduler is not linked; the size test flips the mode. */
static int det_on;
int xbox_GuestDetOn(void) { return det_on; }

static int failures;
static void check(int ok, const char *name)
{
    printf("%s: %s\n", name, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}
static NTSTATUS open_guest(const char *path, ULONG options, HANDLE *h)
{
    XBOX_ANSI_STRING name = {(USHORT)strlen(path), (USHORT)(strlen(path)+1), (PCHAR)path};
    XBOX_OBJECT_ATTRIBUTES oa = {0};
    XBOX_IO_STATUS_BLOCK ios = {0};
    oa.ObjectName = &name; oa.Attributes = 0x40; *h = NULL;
    return xbox_NtCreateFile(h, 0x80000000u, &oa, &ios, NULL, 0x80, 0,
                             XBOX_FILE_OPEN, options);
}
static int query(HANDLE h, int directory, int restart)
{
    union { uint64_t alignment; unsigned char bytes[512]; } buf = {0};
    XBOX_IO_STATUS_BLOCK ios = {0};
    XBOX_ANSI_STRING mask = {5, 6, "*.sav"};
    NTSTATUS st = xbox_NtQueryDirectoryFile(h, NULL, NULL, NULL, &ios,
        buf.bytes, sizeof buf.bytes, XboxFileDirectoryInformation, &mask, restart);
    PXBOX_FILE_DIRECTORY_INFORMATION entry = (void *)buf.bytes;
    char expected[16]; snprintf(expected, sizeof expected, "dir%d-", directory);
    return st == STATUS_SUCCESS && entry->FileNameLength == strlen(expected)+5 &&
        ios.Information >= entry->FileNameLength &&
        memcmp(entry->FileName, expected, strlen(expected)) == 0 &&
        memcmp(entry->FileName+entry->FileNameLength-4, ".sav", 4) == 0;
}
static int descriptor_count(void)
{
    int n = 0;
    for (int fd=0;fd<4096;fd++) if (fcntl(fd, F_GETFD) != -1) n++;
    return n;
}
static void lifetime(void)
{
    int fresh=0, reuse=0, completed=0; uintptr_t previous=0;
    int before = descriptor_count();
    for (int i=0;i<300;i++) {
        char path[32]; HANDLE h=NULL;
        snprintf(path,sizeof path,"z:\\dir%d",i%8);
        NTSTATUS st=open_guest(path,XBOX_FILE_DIRECTORY_FILE,&h);
        if (st != STATUS_SUCCESS || !h) { failures++; break; }
        reuse += previous == (uintptr_t)h; previous=(uintptr_t)h;
        fresh += query(h,i%8,0); /* do not use RestartScan to mask stale state */
        if (xbox_NtClose(h) != STATUS_SUCCESS) failures++;
        completed++;
    }
    printf("abandoned searches: fresh=%d/300 completed=%d reused=%d\n",fresh,completed,reuse);
    check(fresh==300 && completed==300,"300 partial searches start in the requested directory");
    int after=descriptor_count();
    printf("open descriptors: before=%d after=%d\n",before,after);
    check(before==after,"partial-search close releases directory descriptors");
}
static void independent_searches(void)
{
    HANDLE a=NULL,b=NULL;int ok=1;
    ok &= open_guest("z:\\dir0",XBOX_FILE_DIRECTORY_FILE,&a)==STATUS_SUCCESS;
    ok &= open_guest("z:\\dir1",XBOX_FILE_DIRECTORY_FILE,&b)==STATUS_SUCCESS;
    if (a && b) {
        ok &= query(a,0,0) && query(b,1,0);
        ok &= xbox_NtClose(a)==STATUS_SUCCESS; a=NULL;
        ok &= query(b,1,0); /* closing a must not drop b's enumeration */
        ok &= query(b,1,1); /* restart still works */
    } else ok=0;
    if(a)xbox_NtClose(a);if(b)xbox_NtClose(b);
    check(ok,"closing one search preserves another live search and RestartScan");
    HANDLE h=NULL;
    ok=open_guest("z:\\dir2",XBOX_FILE_DIRECTORY_FILE,&h)==STATUS_SUCCESS;
    if(h)ok &= xbox_NtClose(h)==STATUS_SUCCESS;else ok=0;
    check(ok,"directory close without enumeration");
    h=NULL;ok=open_guest("z:\\dir0\\dir0-a.sav",0,&h)==STATUS_SUCCESS;
    if(h)ok &= xbox_NtClose(h)==STATUS_SUCCESS;else ok=0;
    check(ok,"ordinary file close");
    check(xbox_NtClose(NULL)==STATUS_INVALID_HANDLE,"null close retains invalid-handle status");
}
/* FileFsSizeInformation on a host-backed drive (the game's D:, not the RAM
 * cache's Z:): the host disk's free space normally, and in the deterministic
 * mode a fixed volume, since the host's moves between runs. */
static void volume_size(void)
{
    HANDLE h=NULL; XBOX_IO_STATUS_BLOCK ios={0}; XBOX_FILE_FS_SIZE_INFORMATION fs;
    int ok=open_guest("d:\\",XBOX_FILE_DIRECTORY_FILE,&h)==STATUS_SUCCESS && h;
    memset(&fs,0,sizeof fs);
    ok = ok && xbox_NtQueryVolumeInformationFile(h,&ios,&fs,sizeof fs,XboxFileFsSizeInformation)==STATUS_SUCCESS;
    check(ok && fs.BytesPerSector*fs.SectorsPerAllocationUnit==16384 &&
          fs.TotalAllocationUnits.QuadPart>0,"volume size from the host disk");
    det_on=1; memset(&fs,0,sizeof fs);
    ok = ok && xbox_NtQueryVolumeInformationFile(h,&ios,&fs,sizeof fs,XboxFileFsSizeInformation)==STATUS_SUCCESS;
    det_on=0;
    check(ok && fs.TotalAllocationUnits.QuadPart==1048576 &&
          fs.AvailableAllocationUnits.QuadPart==524288 &&
          fs.BytesPerSector*fs.SectorsPerAllocationUnit==16384,
          "deterministic mode reports a fixed volume");
    if (h) xbox_NtClose(h);
}
/* File times on the host-backed drive: the host's normally, and in the
 * deterministic mode the fixed 2004-01-01, since a file the run creates
 * carries the wall clock. */
static void file_times(void)
{
    HANDLE h=NULL; XBOX_IO_STATUS_BLOCK ios={0}; XBOX_FILE_NETWORK_OPEN_INFORMATION ni;
    int ok=open_guest("d:\\",XBOX_FILE_DIRECTORY_FILE,&h)==STATUS_SUCCESS && h;
    memset(&ni,0,sizeof ni);
    ok = ok && xbox_NtQueryInformationFile(h,&ios,&ni,sizeof ni,XboxFileNetworkOpenInformation)==STATUS_SUCCESS;
    check(ok && ni.LastWriteTime.QuadPart>XBOX_DET_FILETIME,"file times from the host");
    det_on=1; memset(&ni,0,sizeof ni);
    ok = ok && xbox_NtQueryInformationFile(h,&ios,&ni,sizeof ni,XboxFileNetworkOpenInformation)==STATUS_SUCCESS;
    det_on=0;
    check(ok && ni.CreationTime.QuadPart==XBOX_DET_FILETIME &&
          ni.LastAccessTime.QuadPart==XBOX_DET_FILETIME &&
          ni.LastWriteTime.QuadPart==XBOX_DET_FILETIME &&
          ni.ChangeTime.QuadPart==XBOX_DET_FILETIME,
          "deterministic mode reports fixed file times");
    if (h) xbox_NtClose(h);
}
/* The Saves page's busy guard (openspec overlay-saves, D4): a file open in
 * the saves is busy, a closed one stays busy for the quiet window, a folder
 * handle alone is not, and a child opened relative to a tracked folder (as
 * XDeleteSaveGame opens them) counts. The cache partition never does.
 * Every touch moves the generation; a handle that NtDuplicateObject closes
 * with DUPLICATE_CLOSE_SOURCE leaves the table without an NtClose. */
static void saves_guard(const char *root)
{
    char path[512], want[512];
    HANDLE d=NULL, f=NULL, c=NULL;
    XBOX_ANSI_STRING name = {5, 6, "f.bin"};
    XBOX_OBJECT_ATTRIBUTES oa = {0};
    XBOX_IO_STATUS_BLOCK ios = {0};
    unsigned gen;
    int ok;

    check(xbox_path_is_save("\\Device\\Harddisk0\\Partition1\\UDATA\\4d530065\\a")
          && xbox_path_is_save("\\Device\\Harddisk0\\Partition1\\TDATA\\4d530065")
          && xbox_path_is_save("U:\\x") && xbox_path_is_save("T:\\x")
          && !xbox_path_is_save("\\Device\\Harddisk0\\Partition1\\CACHE\\a")
          && !xbox_path_is_save("z:\\dir0") && !xbox_path_is_save("d:\\x")
          && !xbox_path_is_save("f.bin"), "saves: which guest paths are saves");
    snprintf(want,sizeof want,"%s/UDATA",root);
    check(xbox_path_save_root(0,path,sizeof path) && strcmp(path,want)==0,
          "saves: the UDATA root");
    check(!xbox_saves_busy(),"saves: idle before any save access");

    gen = xbox_saves_gen();
    ok = open_guest("z:\\dir0\\dir0-a.sav",0,&c)==STATUS_SUCCESS;
    check(ok && !xbox_saves_busy(),"saves: a cache file is not a save");
    if (c) xbox_NtClose(c);
    check(xbox_saves_gen()==gen,"saves: a cache file leaves the generation alone");

    ok = open_guest("\\Device\\Harddisk0\\Partition1\\UDATA\\4d530065\\s",
                    XBOX_FILE_DIRECTORY_FILE,&d)==STATUS_SUCCESS && d;
    check(ok && xbox_saves_busy(),"saves: busy right after the title opens its save folder");
    check(xbox_saves_gen()!=gen,"saves: opening the save folder moves the generation");
    usleep(2100*1000);
    check(ok && !xbox_saves_busy(),"saves: an open folder alone is quiet after the window");

    oa.ObjectName=&name; oa.Attributes=0x40; oa.RootDirectory=d;
    ok = ok && xbox_NtCreateFile(&f,0x80000000u,&oa,&ios,NULL,0x80,0,XBOX_FILE_OPEN,0)
               ==STATUS_SUCCESS && f;
    check(ok && xbox_saves_busy(),"saves: a file opened relative to the save folder is busy");
    usleep(2100*1000);
    check(ok && xbox_saves_busy(),"saves: busy while the file stays open");
    if (f) xbox_NtClose(f);
    check(xbox_saves_busy(),"saves: still busy just after the close");
    if (d) xbox_NtClose(d);
    usleep(2100*1000);
    check(!xbox_saves_busy(),"saves: quiet once the window has passed");

    /* NtDuplicateObject with DUPLICATE_CLOSE_SOURCE and no copy kept: the
     * source must leave the table though NtClose never sees it. */
    f=NULL;
    ok = open_guest("\\Device\\Harddisk0\\Partition1\\UDATA\\4d530065\\s\\f.bin",0,&f)
         ==STATUS_SUCCESS && f;
    check(ok && xbox_saves_busy(),"saves: busy with the file open again");
    gen = xbox_saves_gen();
    xbox_saves_duplicated(f,NULL,1);
    check(xbox_saves_gen()!=gen,"saves: a duplicate moves the generation");
    usleep(2100*1000);
    check(!xbox_saves_busy(),"saves: a handle closed by its duplicate is not open");
    if (f) xbox_NtClose(f);
}
/* Read filters (file_read_filter.h, the mod API's file_read): a file whose
 * name ends with the suffix has its reads seen, with the file offset of
 * the first byte (given, or the file position for a sequential read), and
 * changed before the caller gets them; another file is left alone; a
 * read past the end calls nothing; a closed handle forgets its filters.
 * A read with an event and a status block runs the filters before either
 * says the read is done: a guest thread waiting on them never sees the
 * bytes unfiltered. */
static uint64_t s_rf_off[8]; static uint32_t s_rf_len[8]; static int s_rf_n;
static HANDLE s_rf_event; static XBOX_IO_STATUS_BLOCK *s_rf_ios;
static int s_rf_early;              /* a filter call saw the read already done */
static void rf_fn(uint64_t off, uint8_t *buf, uint32_t len, void *user)
{
    (void)user;
    if (s_rf_n < 8) { s_rf_off[s_rf_n] = off; s_rf_len[s_rf_n] = len; }
    s_rf_n++;
    if (s_rf_event && WaitForSingleObject(s_rf_event, 0) != WAIT_TIMEOUT) s_rf_early = 1;
    if (s_rf_ios && s_rf_ios->Status == STATUS_SUCCESS) s_rf_early = 1;
    for (uint32_t i = 0; i < len; i++) buf[i] ^= 0xFF;
}
static int rf_read(HANDLE h, uint8_t *buf, ULONG len, long long at)
{
    XBOX_IO_STATUS_BLOCK ios = {0};
    LARGE_INTEGER off; off.QuadPart = at;
    NTSTATUS st = xbox_NtReadFile(h, NULL, NULL, NULL, &ios, buf, len, at >= 0 ? &off : NULL);
    return st == STATUS_SUCCESS ? (int)ios.Information : -1;
}
static void read_filters(const char *root)
{
    char path[512]; uint8_t data[256], buf[64]; HANDLE h=NULL, o=NULL; int ok;
    for (int i=0;i<256;i++) data[i]=(uint8_t)i;
    snprintf(path,sizeof path,"%s/Cache/dir0/data.afs",root);
    {FILE *f=fopen(path,"wb");if(!f){failures++;return;}fwrite(data,1,sizeof data,f);fclose(f);}
    check(xbox_file_read_filter_add("/DIR0/Data.afs",rf_fn,NULL),"read filter: added (any case, either slash)");
    /* The game's D:, host files (as Auto Modellista's AFS archives). */
    ok=open_guest("d:\\Cache\\dir0\\data.afs",0,&h)==STATUS_SUCCESS && h;
    check(ok && xbox_file_read_filter_of(h)!=0,"read filter: the file's handle has it");
    ok = ok && rf_read(h,buf,16,100)==16;
    check(ok && s_rf_n==1 && s_rf_off[0]==100 && s_rf_len[0]==16 && buf[0]==(uint8_t)~100
          && buf[15]==(uint8_t)~115,"read filter: an offset read, seen and changed");
    ok = ok && rf_read(h,buf,8,-1)==8;
    check(ok && s_rf_n==2 && s_rf_off[1]==116 && buf[0]==(uint8_t)~116,
          "read filter: a sequential read at the file position");
    ok = ok && rf_read(h,buf,64,240)==16;
    check(ok && s_rf_n==3 && s_rf_len[2]==16,"read filter: a short read, its length");
    rf_read(h,buf,8,256);
    check(s_rf_n==3,"read filter: a read past the end calls nothing");
    {
        XBOX_IO_STATUS_BLOCK ios; LARGE_INTEGER off; NTSTATUS st;
        memset(&ios,0,sizeof ios); ios.Status=STATUS_PENDING; off.QuadPart=32;
        s_rf_event=CreateEventA(NULL,TRUE,FALSE,NULL); s_rf_ios=&ios;
        st=s_rf_event ? xbox_NtReadFile(h,s_rf_event,NULL,NULL,&ios,buf,16,&off) : -1;
        check(st==STATUS_SUCCESS && s_rf_n==4 && !s_rf_early && ios.Status==STATUS_SUCCESS
              && ios.Information==16 && WaitForSingleObject(s_rf_event,0)==WAIT_OBJECT_0
              && buf[0]==(uint8_t)~32 && buf[15]==(uint8_t)~47,
              "read filter: an event read, filtered before its status and event say done");
        if(s_rf_event)CloseHandle(s_rf_event);
        s_rf_event=NULL; s_rf_ios=NULL;
    }
    ok=open_guest("d:\\Cache\\dir0\\dir0-a.sav",0,&o)==STATUS_SUCCESS && o;
    check(ok && xbox_file_read_filter_of(o)==0,"read filter: another file is not filtered");
    if(o)xbox_NtClose(o);
    if(h)xbox_NtClose(h);
    check(!xbox_file_read_filter_of(h),"read filter: a closed handle forgets it");
    xbox_file_read_filter_remove(rf_fn,NULL);
    check(xbox_file_read_filter_count()==0,"read filter: removed");
    unlink(path);
}
int main(void)
{
    char root[]="/tmp/xbox-dir-search-XXXXXX",path[512];
    if(!mkdtemp(root))return 2;
    snprintf(path,sizeof path,"%s/Cache",root);if(mkdir(path,0700))return 2;
    for(int i=0;i<8;i++) {
        snprintf(path,sizeof path,"%s/Cache/dir%d",root,i);if(mkdir(path,0700))return 2;
        for(int j=0;j<4;j++) {
            snprintf(path,sizeof path,"%s/Cache/dir%d/dir%d-%c.%s",root,i,i,'a'+j,j<3?"sav":"txt");
            FILE *f=fopen(path,"wb");if(!f)return 2;fclose(f);
        }
    }
    snprintf(path,sizeof path,"%s/UDATA",root);if(mkdir(path,0700))return 2;
    snprintf(path,sizeof path,"%s/UDATA/4d530065",root);if(mkdir(path,0700))return 2;
    snprintf(path,sizeof path,"%s/UDATA/4d530065/s",root);if(mkdir(path,0700))return 2;
    snprintf(path,sizeof path,"%s/UDATA/4d530065/s/f.bin",root);
    {FILE *f=fopen(path,"wb");if(!f)return 2;fclose(f);}
    xbox_path_init(root,root);
    lifetime();independent_searches();volume_size();file_times();saves_guard(root);
    read_filters(root);
    snprintf(path,sizeof path,"%s/UDATA/4d530065/s/f.bin",root);unlink(path);
    snprintf(path,sizeof path,"%s/UDATA/4d530065/s",root);rmdir(path);
    snprintf(path,sizeof path,"%s/UDATA/4d530065",root);rmdir(path);
    snprintf(path,sizeof path,"%s/UDATA",root);rmdir(path);
    for(int i=0;i<8;i++) {
        for(int j=0;j<4;j++) {
            snprintf(path,sizeof path,"%s/Cache/dir%d/dir%d-%c.%s",root,i,i,'a'+j,j<3?"sav":"txt");unlink(path);
        }
        snprintf(path,sizeof path,"%s/Cache/dir%d",root,i);rmdir(path);
    }
    snprintf(path,sizeof path,"%s/Cache",root);rmdir(path);rmdir(root);
    return failures?1:0;
}
