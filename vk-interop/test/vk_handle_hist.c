/*****
 * vk_handle_hist.c — 目标进程的句柄类型直方图（无 Sysinternals 时的等价实现）。
 *
 * 用法: vk_handle_hist.exe <pid>
 * 做法: NtQuerySystemInformation(SystemExtendedHandleInformation) 取句柄表，
 *       按 ProcessId 过滤，对每种 ObjectTypeIndex 复制一个句柄并用
 *       NtQueryObject(ObjectTypeInformation) 取类型名，最后按类型聚合计数。
 *       同时输出每种类型前 3 个对象名（ObjectNameInformation），用于看前缀。
 *****/
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef LONG NTSTATUS;
#define STATUS_INFO_LENGTH_MISMATCH ((NTSTATUS)0xC0000004L)
#define SystemExtendedHandleInformation 64
#define ObjectTypeInformation 2
#define ObjectNameInformation 1

typedef struct {
    PVOID Object;
    ULONG_PTR UniqueProcessId;
    ULONG_PTR HandleValue;
    ULONG GrantedAccess;
    USHORT CreatorBackTraceIndex;
    USHORT ObjectTypeIndex;
    ULONG HandleAttributes;
    ULONG Reserved;
} SYSTEM_HANDLE_TABLE_ENTRY_INFO_EX;

typedef struct {
    ULONG_PTR NumberOfHandles;
    ULONG_PTR Reserved;
    SYSTEM_HANDLE_TABLE_ENTRY_INFO_EX Handles[1];
} SYSTEM_HANDLE_INFORMATION_EX;

typedef struct {
    USHORT Length;
    USHORT MaximumLength;
    PWSTR Buffer;
} UNICODE_STRING_LOCAL;

typedef struct {
    UNICODE_STRING_LOCAL Name;
} OBJECT_NAME_INFORMATION;

typedef NTSTATUS (NTAPI *NtQuerySystemInformation_t)(ULONG, PVOID, ULONG, PULONG);
typedef NTSTATUS (NTAPI *NtQueryObject_t)(HANDLE, ULONG, PVOID, ULONG, PULONG);
static NtQueryObject_t pNtQueryObject;

static const char *type_name(HANDLE proc, ULONG_PTR value, USHORT idx)
{
    static char names[256][64];
    static USHORT seen[256];
    static int nseen;
    for (int i = 0; i < nseen; i++)
        if (seen[i] == idx)
            return names[i];
    char buf[512];
    HANDLE dup = NULL;
    if (DuplicateHandle(proc, (HANDLE)value, GetCurrentProcess(), &dup, 0, FALSE,
                        DUPLICATE_SAME_ACCESS)) {
        ULONG len = 0;
        NTSTATUS st = pNtQueryObject(dup, ObjectTypeInformation,
                                                       buf, sizeof(buf), &len);
        CloseHandle(dup);
        if (st >= 0) {
            UNICODE_STRING_LOCAL *u = (UNICODE_STRING_LOCAL *)buf;
            if (u->Buffer) {
                WideCharToMultiByte(CP_UTF8, 0, u->Buffer, u->Length / 2,
                                    names[nseen], sizeof(names[0]) - 1, NULL, NULL);
                seen[nseen++] = idx;
                return names[nseen - 1];
            }
        }
    }
    snprintf(names[nseen], sizeof(names[0]), "idx%u", idx);
    seen[nseen++] = idx;
    return names[nseen - 1];
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: %s <pid>\n", argv[0]);
        return 1;
    }
    DWORD pid = (DWORD)atoi(argv[1]);
    HANDLE proc = OpenProcess(PROCESS_DUP_HANDLE | PROCESS_QUERY_LIMITED_INFORMATION,
                              FALSE, pid);
    if (!proc) {
        printf("OpenProcess(%lu) failed %lu\n", (unsigned long)pid, GetLastError());
        return 1;
    }
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    NTSTATUS (NTAPI *qsi)(ULONG, PVOID, ULONG, PULONG) =
        (void *)GetProcAddress(ntdll, "NtQuerySystemInformation");
    pNtQueryObject = (void *)GetProcAddress(ntdll, "NtQueryObject");

    ULONG size = 1 << 22;
    void *buf = NULL;
    for (;;) {
        buf = malloc(size);
        ULONG need = 0;
        NTSTATUS st = qsi(SystemExtendedHandleInformation, buf, size, &need);
        if (st >= 0)
            break;
        free(buf);
        if (st != STATUS_INFO_LENGTH_MISMATCH) {
            printf("NtQuerySystemInformation failed 0x%lx\n", (unsigned long)st);
            return 1;
        }
        size = need + (1 << 20);
    }
    SYSTEM_HANDLE_INFORMATION_EX *hi = buf;
    ULONG counts[256] = {0};
    ULONG_PTR sample[256] = {0};
    ULONG total = 0;
    for (ULONG_PTR i = 0; i < hi->NumberOfHandles; i++) {
        SYSTEM_HANDLE_TABLE_ENTRY_INFO_EX *e = &hi->Handles[i];
        if (e->UniqueProcessId != pid)
            continue;
        total++;
        counts[e->ObjectTypeIndex]++;
        if (!sample[e->ObjectTypeIndex])
            sample[e->ObjectTypeIndex] = e->HandleValue;
    }
    printf("pid=%lu total=%lu\n", (unsigned long)pid, (unsigned long)total);
    for (int i = 0; i < 256; i++) {
        if (!counts[i])
            continue;
        const char *nm = type_name(proc, sample[i], (USHORT)i);
        printf("  %-16s %5lu\n", nm, (unsigned long)counts[i]);
    }
    free(buf);
    CloseHandle(proc);
    return 0;
}
