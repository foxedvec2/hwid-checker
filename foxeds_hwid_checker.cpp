#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <wincrypt.h>
#include <conio.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "user32.lib")

namespace fs = std::filesystem;

namespace {

constexpr SHORT COLS = 94;
constexpr SHORT ROWS = 32;

HANDLE g_out = INVALID_HANDLE_VALUE;

// console

void col(WORD attr)  { SetConsoleTextAttribute(g_out, attr); }
void red()    { col(FOREGROUND_RED | FOREGROUND_INTENSITY); }
void dimred() { col(FOREGROUND_RED); }
void green()  { col(FOREGROUND_GREEN | FOREGROUND_INTENSITY); }
void yellow() { col(FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_INTENSITY); }

int get_cols() {
    CONSOLE_SCREEN_BUFFER_INFO info{};
    if (GetConsoleScreenBufferInfo(g_out, &info))
        return info.srWindow.Right - info.srWindow.Left + 1;
    return COLS;
}

void cls() {
    CONSOLE_SCREEN_BUFFER_INFO info{};
    if (!GetConsoleScreenBufferInfo(g_out, &info))
        return;

    DWORD cells = static_cast<DWORD>(info.dwSize.X) * info.dwSize.Y;
    DWORD n = 0;
    FillConsoleOutputCharacterW(g_out, L' ', cells, { 0, 0 }, &n);
    FillConsoleOutputAttribute(g_out, info.wAttributes, cells, { 0, 0 }, &n);
    SetConsoleCursorPosition(g_out, { 0, 0 });
}

void setup_console() {
    g_out = GetStdHandle(STD_OUTPUT_HANDLE);

    CONSOLE_FONT_INFOEX cfi{};
    cfi.cbSize = sizeof(cfi);
    if (GetCurrentConsoleFontEx(g_out, FALSE, &cfi)) {
        wcscpy_s(cfi.FaceName, L"Consolas");
        cfi.dwFontSize.Y = 20;
        cfi.FontWeight = FW_NORMAL;
        SetCurrentConsoleFontEx(g_out, FALSE, &cfi);
    }

    // window has to shrink before the buffer does
    CONSOLE_SCREEN_BUFFER_INFO csbi{};
    if (GetConsoleScreenBufferInfo(g_out, &csbi)) {
        SHORT w = (std::min)(static_cast<SHORT>(csbi.srWindow.Right - csbi.srWindow.Left + 1), COLS);
        SHORT h = (std::min)(static_cast<SHORT>(csbi.srWindow.Bottom - csbi.srWindow.Top + 1), ROWS);
        SMALL_RECT pre{ 0, 0, static_cast<SHORT>(w - 1), static_cast<SHORT>(h - 1) };
        SetConsoleWindowInfo(g_out, TRUE, &pre);
    }

    SetConsoleScreenBufferSize(g_out, { COLS, ROWS });
    SMALL_RECT full{ 0, 0, COLS - 1, ROWS - 1 };
    SetConsoleWindowInfo(g_out, TRUE, &full);

    // no resizing
    HWND hwnd = GetConsoleWindow();
    if (!hwnd) return;

    LONG_PTR st = GetWindowLongPtrW(hwnd, GWL_STYLE);
    SetWindowLongPtrW(hwnd, GWL_STYLE, st & ~(WS_SIZEBOX | WS_THICKFRAME | WS_MAXIMIZEBOX));

    if (HMENU menu = GetSystemMenu(hwnd, FALSE)) {
        DeleteMenu(menu, SC_SIZE, MF_BYCOMMAND);
        DeleteMenu(menu, SC_MAXIMIZE, MF_BYCOMMAND);
    }

    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
}

void center_out(const std::string& s) {
    int pad = (std::max)(0, (get_cols() - static_cast<int>(s.size())) / 2);
    std::cout << std::string(pad, ' ') << s << '\n';
}

void box(const std::string& title, int width) {
    int len = static_cast<int>(title.size());
    int l = (width - len) / 2;
    int r = width - len - l;
    std::string bar = "+" + std::string(width, '-') + "+";

    center_out(bar);
    center_out("|" + std::string(l, ' ') + title + std::string(r, ' ') + "|");
    center_out(bar);
}

bool ask(const char* label, std::string& out) {
    int pad = (std::max)(0, (get_cols() - 12) / 2);
    std::cout << std::string(pad, ' ') << label;
    return static_cast<bool>(std::getline(std::cin, out));
}

void pause_key() {
    red();
    std::cout << '\n';
    center_out("Press any key...");
    _getch();
}

// buffer has no scrollback, so long reports are shown a page at a time
void page_out(const std::string& text) {
    const int cols = get_cols();
    const int limit = ROWS - 6;
    int used = 0;

    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        int rows = (std::max)(1, (static_cast<int>(line.size()) + cols - 1) / cols);
        if (used + rows > limit) {
            std::cout << "-- more --" << std::flush;
            _getch();
            std::cout << '\r' << std::string(10, ' ') << '\r';
            used = 0;
        }
        std::cout << line << '\n';
        used += rows;
    }
}

// helpers

bool is_admin() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok))
        return false;

    TOKEN_ELEVATION elev{};
    DWORD sz = 0;
    BOOL ok = GetTokenInformation(tok, TokenElevation, &elev, sizeof(elev), &sz);
    CloseHandle(tok);
    return ok && elev.TokenIsElevated != 0;
}

void show_priv(bool admin) {
    if (admin) {
        green();
        center_out("[+] Ran As Administrator");
    } else {
        yellow();
        center_out("[!] Not Ran As Administrator");
    }
    red();
}

fs::path exe_dir() {
    wchar_t buf[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return n ? fs::path(buf).parent_path() : fs::current_path();
}

std::string now_str() {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
    return buf;
}

std::string to_utf8(const wchar_t* ws) {
    if (!ws || !*ws) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    std::string out(n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), n, nullptr, nullptr);
    return out;
}

std::string to_b64(const void* data, DWORD len) {
    const BYTE* p = static_cast<const BYTE*>(data);
    const DWORD flags = CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF;

    DWORD n = 0;
    CryptBinaryToStringA(p, len, flags, nullptr, &n);
    std::string out(n, '\0');
    CryptBinaryToStringA(p, len, flags, out.data(), &n);
    out.resize(n);
    return out;
}

bool save_file(const char* name, const char* title, const std::string& data) {
    std::ofstream f(exe_dir() / name);
    if (!f) return false;

    f << "============================================================\n"
      << title << " - " << now_str() << "\n"
      << "============================================================\n\n"
      << data;
    return f.good();
}

// network

const char* if_status_name(IF_OPER_STATUS s) {
    switch (s) {
    case IfOperStatusUp:             return "Up";
    case IfOperStatusDown:           return "Down";
    case IfOperStatusTesting:        return "Testing";
    case IfOperStatusDormant:        return "Dormant";
    case IfOperStatusNotPresent:     return "Not present";
    case IfOperStatusLowerLayerDown: return "Lower layer down";
    default:                         return "Unknown";
    }
}

std::string get_macs() {
    const ULONG flags = GAA_FLAG_INCLUDE_PREFIX | GAA_FLAG_INCLUDE_ALL_INTERFACES;

    ULONG len = 0;
    GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, nullptr, &len);
    if (!len) return "No adapters\n";

    std::vector<BYTE> buf(len);
    auto* list = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    ULONG rc = GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, list, &len);
    if (rc != NO_ERROR) return "GetAdaptersAddresses error " + std::to_string(rc) + "\n";

    std::ostringstream out;
    int n = 0;
    for (auto* a = list; a; a = a->Next) {
        out << "Adapter #" << ++n << "\n"
            << "Name: " << to_utf8(a->FriendlyName) << "\n"
            << "Desc: " << to_utf8(a->Description) << "\n"
            << "DNS Suffix: " << to_utf8(a->DnsSuffix) << "\n"
            << "MAC: ";

        if (!a->PhysicalAddressLength)
            out << "N/A";
        for (ULONG i = 0; i < a->PhysicalAddressLength; ++i) {
            char hex[4];
            std::snprintf(hex, sizeof(hex), "%02X", a->PhysicalAddress[i]);
            out << (i ? ":" : "") << hex;
        }

        out << "\n"
            << "Status: " << if_status_name(a->OperStatus) << "\n"
            << "IfType: " << a->IfType << "\n"
            << "IfIndex IPv4/IPv6: " << a->IfIndex << " / " << a->Ipv6IfIndex << "\n\n";
    }

    out << "Total: " << n << "\n";
    return out.str();
}

// powershell

const std::wstring kPsScript = LR"PS(
[Console]::OutputEncoding = New-Object System.Text.UTF8Encoding($false)
$ProgressPreference = 'SilentlyContinue'
$ErrorActionPreference = 'Stop'

function Section($title, $body) {
    "[$title]"
    try {
        $r = @(& $body)
        if ($r.Count) { ($r | Format-List | Out-String -Width 300).Trim() } else { 'None' }
    } catch {
        'ERR: ' + $_.Exception.Message
    }
    ''
}

function Cim($class, $props) {
    Get-CimInstance -ClassName $class | Select-Object $props
}

Section 'MOTHERBOARD' { Cim Win32_BaseBoard Manufacturer,Product,Version,SerialNumber,Tag,HostingBoard,PoweredOn }
Section 'BIOS' { Cim Win32_BIOS Manufacturer,Name,SMBIOSBIOSVersion,Version,SerialNumber,ReleaseDate,SMBIOSPresent,BIOSVersion }
Section 'SYSTEM PRODUCT / UUID' { Cim Win32_ComputerSystemProduct Vendor,Name,Version,IdentifyingNumber,UUID,SKUNumber }
Section 'COMPUTER SYSTEM' { Cim Win32_ComputerSystem Name,Manufacturer,Model,SystemType,Domain,TotalPhysicalMemory,NumberOfProcessors,HypervisorPresent }
Section 'DISK DRIVES' { Cim Win32_DiskDrive Model,SerialNumber,FirmwareRevision,MediaType,InterfaceType,PNPDeviceID,DeviceID,Size,Status,Partitions }
Section 'PHYSICAL DISKS' { Get-PhysicalDisk | Select-Object FriendlyName,SerialNumber,UniqueId,MediaType,BusType,HealthStatus,OperationalStatus,Size,FirmwareVersion }
Section 'LOGICAL DISKS' { Cim Win32_LogicalDisk DeviceID,VolumeName,FileSystem,VolumeSerialNumber,DriveType,Size,FreeSpace }
Section 'VOLUMES' { Get-Volume | Select-Object DriveLetter,FileSystemLabel,FileSystem,UniqueId,Path,Size,SizeRemaining,HealthStatus,OperationalStatus }
Section 'CPU' { Cim Win32_Processor Name,Manufacturer,ProcessorId,DeviceID,NumberOfCores,NumberOfLogicalProcessors,MaxClockSpeed,CurrentClockSpeed,SocketDesignation,Architecture }
Section 'RAM' { Cim Win32_PhysicalMemory BankLabel,DeviceLocator,Manufacturer,PartNumber,SerialNumber,Capacity,Speed,ConfiguredClockSpeed,SMBIOSMemoryType,MemoryType }
Section 'GPU' { Cim Win32_VideoController Name,AdapterCompatibility,VideoProcessor,PNPDeviceID,DeviceID,DriverVersion,DriverDate,AdapterRAM,CurrentHorizontalResolution,CurrentVerticalResolution,Status }
Section 'TPM (Get-Tpm)' { Get-Tpm | Select-Object TpmPresent,TpmReady,TpmEnabled,TpmActivated,TpmOwned,RestartPending,ManufacturerId,ManufacturerIdTxt,ManufacturerVersion,ManufacturerVersionFull20,AutoProvisioning,LockedOut,LockoutCount,LockoutMax,LockoutHealTime }
Section 'TPM (Win32_Tpm)' { Get-CimInstance -Namespace 'root/CIMV2/Security/MicrosoftTpm' -ClassName Win32_Tpm | Select-Object SpecVersion,ManufacturerId,ManufacturerVersion,IsEnabled_InitialValue,IsActivated_InitialValue,IsOwned_InitialValue,PhysicalPresenceVersionInfo }
Section 'MACHINE GUID' { (Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Cryptography' -Name MachineGuid).MachineGuid }
Section 'OPERATING SYSTEM' { Cim Win32_OperatingSystem Caption,Version,BuildNumber,OSArchitecture,InstallDate,LastBootUpTime,SerialNumber,WindowsDirectory,SystemDrive }
Section 'WINDOWS VERSION' { Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion' | Select-Object ProductName,DisplayVersion,CurrentBuild,UBR,ProductId,InstallDate }
Section 'SECURE BOOT' { 'Enabled: ' + (Confirm-SecureBootUEFI) }
)PS";

// not _popen: cmd.exe caps the command line at 8191 chars, the encoded script is longer
std::string run_ps() {
    std::string b64 = to_b64(kPsScript.data(), static_cast<DWORD>(kPsScript.size() * sizeof(wchar_t)));
    std::wstring cmd = L"powershell.exe -NoLogo -NoProfile -NonInteractive -EncodedCommand ";
    cmd.append(b64.begin(), b64.end());

    SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0))
        return "ERR: CreatePipe failed\n";
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

    // stdin must be NUL or powershell can hang waiting on it
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul;
    si.hStdOutput = wr;
    si.hStdError = nul;

    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(wr);
    CloseHandle(nul);
    if (!ok) {
        CloseHandle(rd);
        return "ERR: could not start powershell.exe\n";
    }

    std::string out;
    char buf[4096];
    DWORD n = 0;
    while (ReadFile(rd, buf, sizeof(buf), &n, nullptr) && n)
        out.append(buf, n);

    CloseHandle(rd);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    out.erase(std::remove(out.begin(), out.end(), '\r'), out.end());
    return out.empty() ? "ERR: powershell returned nothing\n" : out;
}

// screens

bool confirm_non_admin() {
    for (;;) {
        cls();
        red();
        std::cout << "\n\n";
        box("WARNING: NON-ADMIN SCAN", 52);
        std::cout << '\n';

        yellow();
        center_out("[!] Not Ran As Administrator");
        std::cout << '\n';
        center_out("Some hardware, TPM, firmware, or disk queries");
        center_out("may be restricted or return access denied.");
        std::cout << '\n';

        red();
        center_out("Are you sure you want to continue?");
        std::cout << '\n';
        center_out("[Y] Yes, continue     [N] No, go back");
        std::cout << '\n';

        std::string ans;
        if (!ask("Continue? ", ans)) return false;
        if (!ans.empty()) {
            char c = static_cast<char>(std::tolower(static_cast<unsigned char>(ans[0])));
            if (c == 'y') return true;
            if (c == 'n') return false;
        }

        yellow();
        std::cout << '\n';
        center_out("[!] Type y or n");
        Sleep(500);
    }
}

void scan_header(const char* title, bool admin) {
    cls();
    red();
    box(title, 44);
    std::cout << '\n';
    show_priv(admin);
    std::cout << '\n';
}

void full_scan() {
    bool admin = is_admin();
    if (!admin && !confirm_non_admin()) return;

    scan_header("FULL HWID SCAN", admin);
    center_out("Scanning...");

    std::string macs = get_macs();
    std::string full = std::string("[PRIVILEGE]\n") +
                       (admin ? "Ran As Administrator" : "Not Ran As Administrator") + "\n\n" +
                       run_ps() +
                       "[NETWORK / MAC]\n" + macs;

    bool ok_hwid = save_file("hwid.txt", "FULL HWID SCAN", full);
    bool ok_mac  = save_file("mac.txt",  "MAC SCAN",       macs);

    cls();
    dimred();
    page_out(full);

    std::cout << '\n';
    red();
    center_out(ok_hwid ? "[+] Wrote hwid.txt" : "[-] Could not write hwid.txt");
    center_out(ok_mac  ? "[+] Wrote mac.txt"  : "[-] Could not write mac.txt");
    pause_key();
}

void mac_scan() {
    scan_header("MAC ADDRESS SCAN", is_admin());

    std::string macs = get_macs();
    bool ok_mac = save_file("mac.txt", "MAC SCAN", macs);

    dimred();
    page_out(macs);

    std::cout << '\n';
    red();
    center_out(ok_mac ? "[+] Wrote mac.txt" : "[-] Could not write mac.txt");
    pause_key();
}

void menu() {
    for (;;) {
        cls();
        red();
        std::cout << "\n\n";
        box("FOXED'S HWID CHECKER", 42);
        std::cout << '\n';
        show_priv(is_admin());
        std::cout << "\n\n";
        center_out("[1] Full HWID Scan");
        center_out("[2] Check MAC Addresses");
        center_out("[3] Exit");
        std::cout << '\n';

        std::string pick;
        if (!ask("> ", pick)) break;

        if (pick == "1")      full_scan();
        else if (pick == "2") mac_scan();
        else if (pick == "3") break;
        else {
            yellow();
            std::cout << '\n';
            center_out("[!] Invalid option");
            Sleep(500);
        }
    }
}

} // namespace

int main() {
    SetConsoleTitleW(L"foxed's hwid checker");
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    setup_console();
    menu();
    return 0;
}
