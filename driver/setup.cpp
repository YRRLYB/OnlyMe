// OnlyMeMicSetup: explicit install/remove of one root-enumerated audio pair.
// No default device changes, certificate installation or boot configuration.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <setupapi.h>
#include <newdev.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include <devpkey.h>
#include <wincrypt.h>
#include <wintrust.h>
#include <softpub.h>
#include <mscat.h>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace {
namespace fs = std::filesystem;
constexpr GUID media = {0x4d36e96c,0xe325,0x11ce,{0xbf,0xc1,0x08,0x00,0x2b,0xe1,0x03,0x18}};
constexpr wchar_t hardware[] = L"ROOT\\OnlyMeMic\0"; // MULTI_SZ

int failure(const wchar_t* action, DWORD code = GetLastError()) {
    std::wcerr << action << L" failed, Windows error 0x" << std::hex << code << std::dec << L'\n';
    return 1;
}

struct Devices {
    HDEVINFO set = SetupDiGetClassDevsW(&media, L"ROOT", nullptr, 0);
    std::vector<SP_DEVINFO_DATA> found;
    ~Devices() { if (set != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(set); }
    bool read() {
        if (set == INVALID_HANDLE_VALUE) return false;
        SP_DEVINFO_DATA dev{};
        dev.cbSize = sizeof(dev);
        for (DWORD idx = 0; SetupDiEnumDeviceInfo(set, idx, &dev); ++idx) {
            wchar_t ids[1024]{};
            DWORD kind = 0;
            if (SetupDiGetDeviceRegistryPropertyW(set, &dev, SPDRP_HARDWAREID, &kind,
                reinterpret_cast<BYTE*>(ids), sizeof(ids)-sizeof(wchar_t), nullptr) &&
                kind == REG_MULTI_SZ && !_wcsicmp(ids,hardware) && ids[wcslen(ids)+1] == 0)
                found.push_back(dev);
        }
        return GetLastError() == ERROR_NO_MORE_ITEMS;
    }
};

bool running(const SP_DEVINFO_DATA& device) {
    ULONG flags = 0, problem = 0;
    const auto state = CM_Get_DevNode_Status(&flags, &problem, device.DevInst, 0);
    const bool started = state == CR_SUCCESS && (flags & DN_STARTED) && !(flags & DN_HAS_PROBLEM);
    std::wcout << L"OnlyMeMic started=" << started << L" problem=" << problem << L" cm=" << state << L'\n';
    return started;
}

// Use the Windows catalog hash algorithm (PE Authenticode hashing for SYS).
bool catalog_has(const fs::path& file, HANDLE cat) {
    HANDLE f = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    bool ok = false;
    HCATADMIN admin = nullptr;
    if (CryptCATAdminAcquireContext2(&admin, nullptr, L"SHA256", nullptr, 0)) {
        BYTE bytes[32];
        DWORD len = sizeof(bytes);
        if (CryptCATAdminCalcHashFromFileHandle2(admin, f, &len, bytes, 0) && len == sizeof(bytes)) {
            for (auto member = CryptCATEnumerateMember(cat, nullptr); member;
                 member = CryptCATEnumerateMember(cat, member)) {
                auto* data = member->pIndirectData;
                if (data && data->Digest.cbData == len && data->Digest.pbData &&
                    !memcmp(bytes, data->Digest.pbData, len)) {
                    ok = true;
                    break;
                }
            }
        }
        CryptCATAdminReleaseContext(admin, 0);
    }
    CloseHandle(f);
    std::wcout << file.filename().wstring() << (ok ? L" in catalog\n" : L" NOT IN CATALOG\n");
    return ok;
}

LONG trust(const fs::path& path) {
    WINTRUST_FILE_INFO file{};
    file.cbStruct = sizeof(file);
    file.pcwszFilePath = path.c_str();
    WINTRUST_DATA data{};
    data.cbStruct = sizeof(data);
    data.dwUIChoice = WTD_UI_NONE;
    data.fdwRevocationChecks = WTD_REVOKE_NONE;
    data.dwUnionChoice = WTD_CHOICE_FILE;
    data.pFile = &file;
    data.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL;
    data.dwStateAction = WTD_STATEACTION_VERIFY;
    GUID policy = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    const auto status = WinVerifyTrust(nullptr, &policy, &data);
    data.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(nullptr, &policy, &data);
    return status;
}

int check_package(const fs::path& inf, bool install) {
    const auto sys = inf.parent_path() / "OnlyMeMic.sys";
    const auto cat = inf.parent_path() / "OnlyMeMic.cat";
    GUID type{};
    wchar_t klass[64]{};
    if (!SetupDiGetINFClassW(inf.c_str(), &type, klass, ARRAYSIZE(klass), nullptr) || type != media)
        return failure(L"Read MEDIA INF");
    auto name = cat.wstring();
    HANDLE handle = CryptCATOpen(name.data(), CRYPTCAT_OPEN_EXISTING, 0, 0, 0);
    if (handle == INVALID_HANDLE_VALUE) return failure(L"Open catalog");
    const bool present = catalog_has(inf,handle) && catalog_has(sys,handle);
    CryptCATClose(handle);
    if (!present) return 1;
    const auto verdict = trust(cat);
    std::wcout << L"Catalog Windows trust: 0x" << std::hex << verdict << std::dec << L'\n';
    if (verdict != ERROR_SUCCESS) {
        if (verdict != CERT_E_UNTRUSTEDROOT || install)
            return failure(L"Driver catalog trust", static_cast<DWORD>(verdict));
        std::wcout << L"Local test certificate only. Installation blocked on this machine.\n";
        return 2;
    }
    return 0;
}

bool admin_user() {
    SID_IDENTIFIER_AUTHORITY authority = SECURITY_NT_AUTHORITY;
    PSID admins = nullptr;
    BOOL member = FALSE;
    if (AllocateAndInitializeSid(&authority, 2, SECURITY_BUILTIN_DOMAIN_RID,
        DOMAIN_ALIAS_RID_ADMINS, 0,0,0,0,0,0, &admins)) {
        CheckTokenMembership(nullptr, admins, &member);
        FreeSid(admins);
    }
    return member != FALSE;
}

bool remove_device(HDEVINFO set, SP_DEVINFO_DATA& dev, BOOL* reboot) {
    return DiUninstallDevice(nullptr, set, &dev, 0, reboot) != FALSE;
}

int install_device(Devices& devices, const fs::path& inf) {
    if (devices.found.size() > 1) return failure(L"Duplicate OnlyMe devices", ERROR_DUP_NAME);
    if (check_package(inf,true)) return 1;
    if (!admin_user()) return failure(L"Administrator required", ERROR_ELEVATION_REQUIRED);
    wchar_t published[MAX_PATH]{};
    PWSTR fileName = nullptr;
    const bool staged = SetupCopyOEMInfW(inf.c_str(), nullptr, SPOST_PATH, SP_COPY_NOOVERWRITE,
        published, MAX_PATH, nullptr, &fileName) != FALSE;
    if (!staged && GetLastError() != ERROR_FILE_EXISTS) return failure(L"Stage driver");
    const bool fresh = devices.found.empty();
    SP_DEVINFO_DATA dev{};
    dev.cbSize = sizeof(dev);
    if (fresh) {
        if (!SetupDiCreateDeviceInfoW(devices.set, L"MEDIA", &media, L"OnlyMe Virtual Audio", nullptr,
                DICD_GENERATE_ID, &dev) ||
            !SetupDiSetDeviceRegistryPropertyW(devices.set, &dev, SPDRP_HARDWAREID,
                reinterpret_cast<const BYTE*>(hardware), sizeof(hardware)) ||
            !SetupDiCallClassInstaller(DIF_REGISTERDEVICE, devices.set, &dev)) {
            const DWORD error = GetLastError();
            if (staged && fileName) SetupUninstallOEMInfW(fileName, 0, nullptr);
            return failure(L"Register root device", error);
        }
    } else dev = devices.found.front();
    BOOL reboot = FALSE;
    if (!UpdateDriverForPlugAndPlayDevicesW(nullptr, hardware, inf.c_str(), INSTALLFLAG_NONINTERACTIVE, &reboot)) {
        const DWORD error = GetLastError();
        if (!fresh && error == ERROR_NO_MORE_ITEMS && running(dev)) {
            std::wcout << L"Existing driver is current or a better match. No driver was forced.\n";
            return 0;
        }
        if (fresh && !remove_device(devices.set,dev,&reboot)) failure(L"Rollback device");
        if (staged && fileName && !SetupUninstallOEMInfW(fileName,0,nullptr)) failure(L"Rollback driver");
        return failure(L"Bind driver",error);
    }
    if (reboot) return ERROR_SUCCESS_REBOOT_REQUIRED;
    if (running(dev)) return 0;
    if (fresh && !remove_device(devices.set,dev,&reboot)) failure(L"Rollback device");
    if (staged && fileName && !SetupUninstallOEMInfW(fileName,0,nullptr)) failure(L"Rollback driver");
    return failure(L"Start OnlyMeMic",ERROR_DEVICE_NOT_AVAILABLE);
}

int uninstall_device(Devices& devices) {
    if (devices.found.empty()) { std::wcout << L"OnlyMeMic is not installed.\n"; return 0; }
    if (devices.found.size() != 1) return failure(L"Duplicate OnlyMe devices", ERROR_DUP_NAME);
    if (!admin_user()) return failure(L"Administrator required", ERROR_ELEVATION_REQUIRED);
    auto& dev = devices.found.front();
    wchar_t service[128]{};
    if (!SetupDiGetDeviceRegistryPropertyW(devices.set, &dev, SPDRP_SERVICE, nullptr,
        reinterpret_cast<BYTE*>(service), sizeof(service)-sizeof(wchar_t), nullptr) ||
        _wcsicmp(service,L"OnlyMeMic")) return failure(L"Unexpected service",ERROR_INVALID_DATA);
    wchar_t published[MAX_PATH]{};
    DEVPROPTYPE type{};
    if (!SetupDiGetDevicePropertyW(devices.set, &dev, &DEVPKEY_Device_DriverInfPath, &type,
            reinterpret_cast<BYTE*>(published), sizeof(published)-sizeof(wchar_t), nullptr, 0) ||
        type != DEVPROP_TYPE_STRING || _wcsnicmp(published,L"oem",3) ||
        fs::path(published).filename() != published || fs::path(published).extension() != L".inf")
        return failure(L"Read OnlyMe driver package", ERROR_INVALID_DATA);
    BOOL reboot = FALSE;
    if (!remove_device(devices.set,dev,&reboot)) return failure(L"Remove device");
    if (!SetupUninstallOEMInfW(published, 0, nullptr)) return failure(L"Unstage unused package");
    return reboot ? ERROR_SUCCESS_REBOOT_REQUIRED : 0;
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc != 2) {
        std::wcerr << L"OnlyMeMicSetup.exe check | status | install | uninstall\n";
        return 1;
    }
    const std::wstring action(argv[1]);
    wchar_t exe[MAX_PATH]{};
    const auto len = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (!len || len >= MAX_PATH) return failure(L"Read path");
    const auto inf = fs::path(exe).parent_path() / "OnlyMeMic.inf";
    if (action == L"check") return check_package(inf, false);
    Devices devices;
    if (!devices.read()) return failure(L"Enumerate devices");
    if (action == L"status") {
        std::wcout << L"ROOT\\OnlyMeMic instances: " << devices.found.size() << L'\n';
        return devices.found.size() == 1 && running(devices.found.front()) ? 0 : 3;
    }
    if (action == L"install") return install_device(devices, inf);
    if (action == L"uninstall") return uninstall_device(devices);
    return failure(L"Unknown action", ERROR_INVALID_PARAMETER);
}
