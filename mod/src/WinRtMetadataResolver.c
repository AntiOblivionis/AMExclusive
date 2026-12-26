#define COBJMACROS
#include "WinRtMetadataResolver.h"

#include <windows.h>
#include <hstring.h>
#include <rometadata.h>
#include <rometadataapi.h>
#include <winstring.h>

#include <string.h>
#include <wchar.h>

// Standard Windows / ECMA-335 RoMetadata COM identifiers (not Apple-private).
static const CLSID kClsidCorMetaDataDispenser = {
    0xe5cb7a31, 0x7512, 0x11d2, {0x89, 0xce, 0x00, 0x80, 0xc7, 0x92, 0xe5, 0xd8}};
static const IID kIidIMetaDataDispenser = {
    0x809c652e, 0x7396, 0x11d2, {0x97, 0x71, 0x00, 0xa0, 0xc9, 0xb4, 0xd5, 0x0c}};
static const IID kIidIMetaDataImport = {
    0x7dac8207, 0xd3ae, 0x4c75, {0x9b, 0x67, 0x92, 0x80, 0x1a, 0x49, 0x7d, 0x44}};

enum {
    kTokenTypeMask = 0xFF000000u,
    kTokenTypeRef = 0x01000000u,
    kTokenTypeDef = 0x02000000u,
    kTokenMemberRef = 0x0A000000u,
    kTokenTypeSpec = 0x1B000000u,

    kSigCallConvHasThis = 0x20u,
    kSigCallConvGeneric = 0x10u,
    kSigElemBoolean = 0x02u,
    kSigElemU8 = 0x0Bu,
    kSigElemClass = 0x12u,

    kIInspectableSlots = 6u,
    kMaxScopes = 16u,
    kMaxTypeName = 256u,
    kMaxSearchDepth = 8u
};

typedef enum ExpectedReturnKind {
    kReturnClass = 1,
    kReturnBoolean = 2,
    kReturnUInt64 = 3
} ExpectedReturnKind;

typedef struct MetadataStore {
    IMetaDataDispenser* dispenser;
    IMetaDataImport* scopes[kMaxScopes];
    wchar_t paths[kMaxScopes][MAX_PATH];
    size_t scopeCount;
    wchar_t baseDirectory[MAX_PATH];
    bool allowRoResolve;
    bool scannedDirectory;
} MetadataStore;

typedef HRESULT(STDAPICALLTYPE* MetaDataGetDispenserFn)(REFCLSID, REFIID, LPVOID*);
typedef HRESULT(WINAPI* RoGetMetaDataFileFn)(const HSTRING, void*, HSTRING*, void**, ULONG*);

static bool CopyWide(wchar_t* dst, size_t dstCap, const wchar_t* src) {
    if (!dst || dstCap == 0 || !src) return false;
    const size_t len = wcslen(src);
    if (len + 1 > dstCap) return false;
    memcpy(dst, src, (len + 1) * sizeof(wchar_t));
    return true;
}

static bool ReadGuidAttribute(IMetaDataImport* md, mdToken token, GUID* outGuid) {
    const BYTE* blob = NULL;
    ULONG blobLen = 0;
    const HRESULT hr = IMetaDataImport_GetCustomAttributeByName(
        md, token, L"Windows.Foundation.Metadata.GuidAttribute", &blob, &blobLen);
    if (FAILED(hr) || !blob || blobLen < 18u) return false;
    if (blob[0] != 0x01u || blob[1] != 0x00u) return false;
    memcpy(&outGuid->Data1, blob + 2, 4);
    memcpy(&outGuid->Data2, blob + 6, 2);
    memcpy(&outGuid->Data3, blob + 8, 2);
    memcpy(outGuid->Data4, blob + 10, 8);
    return true;
}

static bool ReadCompressedU32(const BYTE** cursor, const BYTE* end, ULONG* outValue) {
    const BYTE* p = *cursor;
    if (p >= end) return false;
    if ((p[0] & 0x80u) == 0u) {
        *outValue = p[0];
        *cursor = p + 1;
        return true;
    }
    if ((p[0] & 0xC0u) == 0x80u) {
        if (end - p < 2) return false;
        *outValue = ((ULONG)(p[0] & 0x3Fu) << 8) | p[1];
        *cursor = p + 2;
        return true;
    }
    if ((p[0] & 0xE0u) == 0xC0u) {
        if (end - p < 4) return false;
        *outValue = ((ULONG)(p[0] & 0x1Fu) << 24) | ((ULONG)p[1] << 16) |
                    ((ULONG)p[2] << 8) | p[3];
        *cursor = p + 4;
        return true;
    }
    return false;
}

static bool DecodeTypeDefOrRefName(IMetaDataImport* md, ULONG codedToken,
                                   wchar_t* outName, ULONG outCap) {
    const ULONG tag = codedToken & 3u;
    const ULONG rid = codedToken >> 2;
    ULONG nameLen = 0;
    if (rid == 0) return false;
    if (tag == 0u) {
        const mdTypeDef td = kTokenTypeDef | rid;
        return SUCCEEDED(IMetaDataImport_GetTypeDefProps(
            md, td, outName, outCap, &nameLen, NULL, NULL)) && nameLen > 0;
    }
    if (tag == 1u) {
        const mdTypeRef tr = kTokenTypeRef | rid;
        return SUCCEEDED(IMetaDataImport_GetTypeRefProps(
            md, tr, NULL, outName, outCap, &nameLen)) && nameLen > 0;
    }
    return false;
}

static bool OpenScopeIfNeeded(MetadataStore* store, const wchar_t* path) {
    if (!store || !store->dispenser || !path || !path[0]) return false;
    for (size_t i = 0; i < store->scopeCount; ++i) {
        if (_wcsicmp(store->paths[i], path) == 0) return true;
    }
    if (store->scopeCount >= kMaxScopes) return false;
    IMetaDataImport* md = NULL;
    const HRESULT hr = IMetaDataDispenser_OpenScope(
        store->dispenser, path, 0 /*ofReadOnly*/, &kIidIMetaDataImport, (IUnknown**)&md);
    if (FAILED(hr) || !md) return false;
    store->scopes[store->scopeCount] = md;
    CopyWide(store->paths[store->scopeCount], MAX_PATH, path);
    ++store->scopeCount;
    return true;
}

static void TryOpenViaRoGetMetaDataFile(MetadataStore* store, const wchar_t* typeName) {
    if (!store || !typeName || !typeName[0]) return;
    HMODULE winTypes = LoadLibraryExW(L"WinTypes.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!winTypes) return;
    const RoGetMetaDataFileFn roGetMetaDataFile =
        (RoGetMetaDataFileFn)GetProcAddress(winTypes, "RoGetMetaDataFile");
    if (roGetMetaDataFile) {
        HSTRING_HEADER nameHeader;
        HSTRING nameString = NULL;
        const size_t len = wcslen(typeName);
        if (len <= UINT32_MAX &&
            SUCCEEDED(WindowsCreateStringReference(
                typeName, (UINT32)len, &nameHeader, &nameString))) {
            HSTRING pathString = NULL;
            if (SUCCEEDED(roGetMetaDataFile(nameString, NULL, &pathString, NULL, NULL)) &&
                pathString) {
                const wchar_t* rawPath = WindowsGetStringRawBuffer(pathString, NULL);
                if (rawPath && rawPath[0]) {
                    OpenScopeIfNeeded(store, rawPath);
                }
                WindowsDeleteString(pathString);
            }
        }
    }
    FreeLibrary(winTypes);
}

static void ScanDirectoryWinMds(MetadataStore* store) {
    if (!store || store->scannedDirectory || !store->baseDirectory[0]) return;
    store->scannedDirectory = true;
    static const wchar_t* const kPatterns[] = {L"%ls\\AMP.*.winmd", L"%ls\\*.winmd"};
    for (size_t p = 0; p < 2 && store->scopeCount < kMaxScopes; ++p) {
        wchar_t pattern[MAX_PATH] = {0};
        if (swprintf_s(pattern, MAX_PATH, kPatterns[p], store->baseDirectory) <= 0) continue;
        WIN32_FIND_DATAW found;
        HANDLE find = FindFirstFileW(pattern, &found);
        if (find == INVALID_HANDLE_VALUE) continue;
        do {
            if ((found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;
            if (p == 1 && _wcsnicmp(found.cFileName, L"Microsoft.", 10) == 0) continue;
            wchar_t fullPath[MAX_PATH] = {0};
            if (swprintf_s(fullPath, MAX_PATH, L"%ls\\%ls", store->baseDirectory, found.cFileName) > 0) {
                OpenScopeIfNeeded(store, fullPath);
            }
        } while (store->scopeCount < kMaxScopes && FindNextFileW(find, &found));
        FindClose(find);
    }
}

static bool FindTypeDefAcrossScopes(MetadataStore* store, const wchar_t* typeName,
                                    IMetaDataImport** outScope, mdTypeDef* outToken) {
    if (!store || !typeName || !typeName[0]) return false;
    for (size_t i = 0; i < store->scopeCount; ++i) {
        mdTypeDef td = 0;
        if (SUCCEEDED(IMetaDataImport_FindTypeDefByName(store->scopes[i], typeName, 0, &td)) &&
            td != 0) {
            *outScope = store->scopes[i];
            *outToken = td;
            return true;
        }
    }
    if (store->allowRoResolve) {
        TryOpenViaRoGetMetaDataFile(store, typeName);
    }
    if (store->baseDirectory[0]) {
        ScanDirectoryWinMds(store);
    }
    for (size_t i = 0; i < store->scopeCount; ++i) {
        mdTypeDef td = 0;
        if (SUCCEEDED(IMetaDataImport_FindTypeDefByName(store->scopes[i], typeName, 0, &td)) &&
            td != 0) {
            *outScope = store->scopes[i];
            *outToken = td;
            return true;
        }
    }
    return false;
}

static bool MatchesMethodSignature(IMetaDataImport* md, PCCOR_SIGNATURE sig, ULONG sigLen,
                                   ExpectedReturnKind expectedReturn,
                                   wchar_t* outReturnClass, size_t outReturnClassCap) {
    if (!sig || sigLen < 3u) return false;
    const BYTE callConv = sig[0];
    if ((callConv & kSigCallConvHasThis) == 0u || (callConv & kSigCallConvGeneric) != 0u) {
        return false;
    }
    const BYTE* cursor = sig + 1;
    const BYTE* end = sig + sigLen;
    ULONG paramCount = 0;
    if (!ReadCompressedU32(&cursor, end, &paramCount) || paramCount != 0u) return false;
    if (cursor >= end) return false;
    const BYTE elemType = *cursor++;
    if (expectedReturn == kReturnBoolean) {
        return elemType == kSigElemBoolean && cursor == end;
    }
    if (expectedReturn == kReturnUInt64) {
        return elemType == kSigElemU8 && cursor == end;
    }
    if (expectedReturn == kReturnClass) {
        if (elemType != kSigElemClass) return false;
        ULONG codedToken = 0;
        if (!ReadCompressedU32(&cursor, end, &codedToken) || cursor != end) return false;
        if (outReturnClass && outReturnClassCap > 0) {
            if (!DecodeTypeDefOrRefName(md, codedToken, outReturnClass, (ULONG)outReturnClassCap)) {
                return false;
            }
        }
        return true;
    }
    return false;
}

static bool FindMethodOnInterface(MetadataStore* store, const wchar_t* interfaceName,
                                  const wchar_t* methodName, ExpectedReturnKind expectedReturn,
                                  AmWinRtMethodBinding* outBinding,
                                  wchar_t* outReturnClass, size_t outReturnClassCap,
                                  unsigned depth) {
    if (depth > kMaxSearchDepth) return false;
    IMetaDataImport* md = NULL;
    mdTypeDef td = 0;
    if (!FindTypeDefAcrossScopes(store, interfaceName, &md, &td)) return false;

    GUID iid;
    if (ReadGuidAttribute(md, td, &iid)) {
        HCORENUM he = 0;
        mdMethodDef methods[128];
        ULONG count = 0;
        uint32_t slot = kIInspectableSlots;
        bool matched = false;
        while (!matched &&
               SUCCEEDED(IMetaDataImport_EnumMethods(md, &he, td, methods, 128, &count)) &&
               count > 0) {
            for (ULONG i = 0; i < count; ++i) {
                wchar_t currentName[kMaxTypeName] = {0};
                ULONG currentNameLen = 0;
                PCCOR_SIGNATURE sig = NULL;
                ULONG sigLen = 0;
                if (SUCCEEDED(IMetaDataImport_GetMethodProps(
                        md, methods[i], NULL, currentName, kMaxTypeName, &currentNameLen,
                        NULL, &sig, &sigLen, NULL, NULL)) &&
                    wcscmp(currentName, methodName) == 0 &&
                    MatchesMethodSignature(md, sig, sigLen, expectedReturn,
                                           outReturnClass, outReturnClassCap)) {
                    outBinding->iid = iid;
                    outBinding->vtableSlot = slot;
                    outBinding->valid = true;
                    matched = true;
                    break;
                }
                ++slot;
            }
        }
        if (he) IMetaDataImport_CloseEnum(md, he);
        if (matched) return true;
    }

    // Search required interfaces (WinRT interface composition).
    HCORENUM heImpl = 0;
    mdInterfaceImpl impls[64];
    ULONG implCount = 0;
    bool found = false;
    while (!found &&
           SUCCEEDED(IMetaDataImport_EnumInterfaceImpls(md, &heImpl, td, impls, 64, &implCount)) &&
           implCount > 0) {
        for (ULONG i = 0; i < implCount; ++i) {
            mdToken cls = 0;
            mdToken iface = 0;
            if (FAILED(IMetaDataImport_GetInterfaceImplProps(md, impls[i], &cls, &iface))) continue;
            wchar_t reqName[kMaxTypeName] = {0};
            ULONG reqLen = 0;
            if ((iface & kTokenTypeMask) == kTokenTypeDef) {
                if (FAILED(IMetaDataImport_GetTypeDefProps(
                        md, iface, reqName, kMaxTypeName, &reqLen, NULL, NULL))) continue;
            } else if ((iface & kTokenTypeMask) == kTokenTypeRef) {
                if (FAILED(IMetaDataImport_GetTypeRefProps(
                        md, iface, NULL, reqName, kMaxTypeName, &reqLen))) continue;
            } else {
                continue;
            }
            if (FindMethodOnInterface(store, reqName, methodName, expectedReturn,
                                      outBinding, outReturnClass, outReturnClassCap, depth + 1)) {
                found = true;
                break;
            }
        }
    }
    if (heImpl) IMetaDataImport_CloseEnum(md, heImpl);
    return found;
}

static bool DecodeCustomAttributeFirstString(const BYTE* blob, ULONG blobLen,
                                             wchar_t* outWide, size_t outWideCap) {
    if (!blob || blobLen < 4u || !outWide || outWideCap == 0) return false;
    if (blob[0] != 0x01u || blob[1] != 0x00u) return false;
    const BYTE* cursor = blob + 2;
    const BYTE* end = blob + blobLen;
    ULONG utf8Len = 0;
    if (!ReadCompressedU32(&cursor, end, &utf8Len) || utf8Len == 0) return false;
    if ((ULONG)(end - cursor) < utf8Len) return false;
    const int converted = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, (const char*)cursor, (int)utf8Len,
        outWide, (int)(outWideCap - 1));
    if (converted <= 0) return false;
    outWide[converted] = L'\0';
    return true;
}

static bool FindStaticMethodOnClass(MetadataStore* store, const wchar_t* className,
                                    const wchar_t* methodName, ExpectedReturnKind expectedReturn,
                                    AmWinRtMethodBinding* outBinding,
                                    wchar_t* outReturnClass, size_t outReturnClassCap) {
    IMetaDataImport* md = NULL;
    mdTypeDef td = 0;
    if (!FindTypeDefAcrossScopes(store, className, &md, &td)) return false;

    HCORENUM he = 0;
    mdCustomAttribute attrs[64];
    ULONG count = 0;
    bool found = false;
    while (!found &&
           SUCCEEDED(IMetaDataImport_EnumCustomAttributes(md, &he, td, 0, attrs, 64, &count)) &&
           count > 0) {
        for (ULONG i = 0; i < count; ++i) {
            mdToken obj = 0;
            mdToken ctor = 0;
            const BYTE* blob = NULL;
            ULONG blobLen = 0;
            if (FAILED(IMetaDataImport_GetCustomAttributeProps(
                    md, attrs[i], &obj, &ctor, &blob, &blobLen))) continue;
            if ((ctor & kTokenTypeMask) != kTokenMemberRef) continue;
            mdToken parent = 0;
            if (FAILED(IMetaDataImport_GetMemberRefProps(
                    md, ctor, &parent, NULL, 0, NULL, NULL, NULL))) continue;
            wchar_t attrType[kMaxTypeName] = {0};
            ULONG attrLen = 0;
            if ((parent & kTokenTypeMask) == kTokenTypeRef) {
                if (FAILED(IMetaDataImport_GetTypeRefProps(
                        md, parent, NULL, attrType, kMaxTypeName, &attrLen))) continue;
            } else if ((parent & kTokenTypeMask) == kTokenTypeDef) {
                if (FAILED(IMetaDataImport_GetTypeDefProps(
                        md, parent, attrType, kMaxTypeName, &attrLen, NULL, NULL))) continue;
            } else {
                continue;
            }
            if (wcscmp(attrType, L"Windows.Foundation.Metadata.StaticAttribute") != 0) continue;
            wchar_t staticsInterface[kMaxTypeName] = {0};
            if (!DecodeCustomAttributeFirstString(blob, blobLen, staticsInterface, kMaxTypeName)) {
                continue;
            }
            if (FindMethodOnInterface(store, staticsInterface, methodName, expectedReturn,
                                      outBinding, outReturnClass, outReturnClassCap, 0)) {
                found = true;
                break;
            }
        }
    }
    if (he) IMetaDataImport_CloseEnum(md, he);
    return found;
}

static bool FindInstanceMethodOnClass(MetadataStore* store, const wchar_t* className,
                                      const wchar_t* methodName, ExpectedReturnKind expectedReturn,
                                      AmWinRtMethodBinding* outBinding,
                                      wchar_t* outReturnClass, size_t outReturnClassCap,
                                      unsigned depth) {
    if (depth > kMaxSearchDepth) return false;
    IMetaDataImport* md = NULL;
    mdTypeDef td = 0;
    if (!FindTypeDefAcrossScopes(store, className, &md, &td)) return false;

    // If a getter returns an interface directly instead of a runtime class,
    // search that interface (and its required interfaces) directly.
    DWORD typeFlags = 0;
    if (SUCCEEDED(IMetaDataImport_GetTypeDefProps(
            md, td, NULL, 0, NULL, &typeFlags, NULL)) &&
        (typeFlags & 0x00000020u /*tdInterface*/) != 0u) {
        return FindMethodOnInterface(store, className, methodName, expectedReturn,
                                     outBinding, outReturnClass, outReturnClassCap, depth);
    }

    HCORENUM he = 0;
    mdInterfaceImpl impls[64];
    ULONG count = 0;
    bool found = false;
    while (!found &&
           SUCCEEDED(IMetaDataImport_EnumInterfaceImpls(md, &he, td, impls, 64, &count)) &&
           count > 0) {
        for (ULONG i = 0; i < count; ++i) {
            mdToken cls = 0;
            mdToken iface = 0;
            if (FAILED(IMetaDataImport_GetInterfaceImplProps(md, impls[i], &cls, &iface))) continue;
            wchar_t ifaceName[kMaxTypeName] = {0};
            ULONG ifaceLen = 0;
            if ((iface & kTokenTypeMask) == kTokenTypeDef) {
                if (FAILED(IMetaDataImport_GetTypeDefProps(
                        md, iface, ifaceName, kMaxTypeName, &ifaceLen, NULL, NULL))) continue;
            } else if ((iface & kTokenTypeMask) == kTokenTypeRef) {
                if (FAILED(IMetaDataImport_GetTypeRefProps(
                        md, iface, NULL, ifaceName, kMaxTypeName, &ifaceLen))) continue;
            } else {
                continue;
            }
            if (FindMethodOnInterface(store, ifaceName, methodName, expectedReturn,
                                      outBinding, outReturnClass, outReturnClassCap, 0)) {
                found = true;
                break;
            }
        }
    }
    if (he) IMetaDataImport_CloseEnum(md, he);
    if (found) return true;

    // Walk base runtime class if the property lives on an ancestor class.
    mdToken extendsToken = 0;
    if (SUCCEEDED(IMetaDataImport_GetTypeDefProps(
            md, td, NULL, 0, NULL, NULL, &extendsToken)) && extendsToken != 0) {
        wchar_t baseName[kMaxTypeName] = {0};
        ULONG baseLen = 0;
        bool hasBase = false;
        if ((extendsToken & kTokenTypeMask) == kTokenTypeDef) {
            hasBase = SUCCEEDED(IMetaDataImport_GetTypeDefProps(
                md, extendsToken, baseName, kMaxTypeName, &baseLen, NULL, NULL));
        } else if ((extendsToken & kTokenTypeMask) == kTokenTypeRef) {
            hasBase = SUCCEEDED(IMetaDataImport_GetTypeRefProps(
                md, extendsToken, NULL, baseName, kMaxTypeName, &baseLen));
        }
        if (hasBase && wcscmp(baseName, L"System.Object") != 0) {
            return FindInstanceMethodOnClass(store, baseName, methodName, expectedReturn,
                                             outBinding, outReturnClass, outReturnClassCap,
                                             depth + 1);
        }
    }
    return false;
}

static void CleanupStore(MetadataStore* store) {
    if (!store) return;
    for (size_t i = 0; i < store->scopeCount; ++i) {
        if (store->scopes[i]) IMetaDataImport_Release(store->scopes[i]);
    }
    if (store->dispenser) IMetaDataDispenser_Release(store->dispenser);
    memset(store, 0, sizeof(*store));
}

bool AmResolveWinRtPlaybackBindings(const wchar_t* winmdDirectoryOverride,
                                    AmWinRtPlaybackBindings* outBindings) {
    if (!outBindings) return false;
    memset(outBindings, 0, sizeof(*outBindings));

    HMODULE roMetadata = LoadLibraryExW(L"RoMetadata.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!roMetadata) return false;
    const MetaDataGetDispenserFn getDispenser =
        (MetaDataGetDispenserFn)GetProcAddress(roMetadata, "MetaDataGetDispenser");
    if (!getDispenser) {
        FreeLibrary(roMetadata);
        return false;
    }

    MetadataStore store;
    memset(&store, 0, sizeof(store));
    if (FAILED(getDispenser(&kClsidCorMetaDataDispenser, &kIidIMetaDataDispenser,
                            (void**)&store.dispenser)) || !store.dispenser) {
        FreeLibrary(roMetadata);
        return false;
    }

    if (winmdDirectoryOverride && winmdDirectoryOverride[0]) {
        CopyWide(store.baseDirectory, MAX_PATH, winmdDirectoryOverride);
        store.allowRoResolve = false;
    } else {
        store.allowRoResolve = true;
        // First let Windows Runtime resolve the packaged WinMD directly.
        TryOpenViaRoGetMetaDataFile(&store, L"AMP.Services.Player");
        wchar_t exePath[MAX_PATH] = {0};
        const DWORD exeLen = GetModuleFileNameW(NULL, exePath, MAX_PATH);
        if (exeLen > 0 && exeLen < MAX_PATH) {
            wchar_t* slash = wcsrchr(exePath, L'\\');
            if (slash) {
                *slash = L'\0';
                CopyWide(store.baseDirectory, MAX_PATH, exePath);
            }
        }
    }

    if (store.baseDirectory[0]) {
        wchar_t primaryWinmd[MAX_PATH] = {0};
        if (swprintf_s(primaryWinmd, MAX_PATH, L"%ls\\AMP.Services.winmd",
                       store.baseDirectory) > 0) {
            OpenScopeIfNeeded(&store, primaryWinmd);
        }
    }

    wchar_t playerClass[kMaxTypeName] = {0};
    wchar_t playerStateClass[kMaxTypeName] = {0};
    wchar_t nowPlayingItemClass[kMaxTypeName] = {0};

    const bool ok =
        FindStaticMethodOnClass(&store, L"AMP.Services.Player", L"get_Current",
                                kReturnClass, &outBindings->playerCurrent,
                                playerClass, kMaxTypeName) &&
        FindInstanceMethodOnClass(&store, playerClass[0] ? playerClass : L"AMP.Services.Player",
                                  L"get_PlayerState", kReturnClass,
                                  &outBindings->playerState,
                                  playerStateClass, kMaxTypeName, 0) &&
        FindInstanceMethodOnClass(&store, playerClass[0] ? playerClass : L"AMP.Services.Player",
                                  L"get_NowPlayingItem", kReturnClass,
                                  &outBindings->nowPlayingItem,
                                  nowPlayingItemClass, kMaxTypeName, 0) &&
        FindInstanceMethodOnClass(&store, playerStateClass, L"get_IsPlaying",
                                  kReturnBoolean, &outBindings->isPlaying, NULL, 0, 0) &&
        FindInstanceMethodOnClass(&store, playerStateClass, L"get_IsPaused",
                                  kReturnBoolean, &outBindings->isPaused, NULL, 0, 0) &&
        FindInstanceMethodOnClass(&store, nowPlayingItemClass, L"get_PlayQueueItemID",
                                  kReturnUInt64, &outBindings->playQueueItemId, NULL, 0, 0);

    CleanupStore(&store);
    FreeLibrary(roMetadata);
    if (!ok) memset(outBindings, 0, sizeof(*outBindings));
    return ok;
}
