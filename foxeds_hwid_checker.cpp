#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#elif _WIN32_WINNT < 0x0600
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#ifndef WINVER
#define WINVER 0x0600
#elif WINVER < 0x0600
#undef WINVER
#define WINVER 0x0600
#endif

// winsock2.h must be included before windows.h.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <conio.h>
#include <cstdio>

#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "advapi32.lib")

namespace fs = std::filesystem;
using namespace std;

namespace {

HANDLE gConsole = GetStdHandle(STD_OUTPUT_HANDLE);

void setRed() {
    SetConsoleTextAttribute(gConsole, FOREGROUND_RED | FOREGROUND_INTENSITY);
}

void resetColor() {
    SetConsoleTextAttribute(
        gConsole,
        FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE
    );
}

fs::path getProgramDirectory() {
    vector<wchar_t> path(32768, L'\0');
    const DWORD length = GetModuleFileNameW(
        nullptr,
        path.data(),
        static_cast<DWORD>(path.size())
    );

    if (length == 0 || length >= path.size()) {
        return fs::current_path();
    }

    return fs::path(wstring(path.data(), length)).parent_path();
}

string getTimestamp() {
    const time_t now = time(nullptr);
    tm localTime{};
    localtime_s(&localTime, &now);

    ostringstream output;
    output << put_time(&localTime, "%Y-%m-%d %H:%M:%S");
    return output.str();
}

bool isRunningElevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return false;
    }

    TOKEN_ELEVATION elevation{};
    DWORD returnedSize = 0;
    const BOOL ok = GetTokenInformation(
        token,
        TokenElevation,
        &elevation,
        sizeof(elevation),
        &returnedSize
    );

    CloseHandle(token);
    return ok && elevation.TokenIsElevated != 0;
}

string base64Encode(const vector<unsigned char>& bytes) {
    static const char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

    string encoded;
    encoded.reserve(((bytes.size() + 2) / 3) * 4);

    for (size_t i = 0; i < bytes.size(); i += 3) {
        const unsigned int a = bytes[i];
        const unsigned int b = (i + 1 < bytes.size()) ? bytes[i + 1] : 0;
        const unsigned int c = (i + 2 < bytes.size()) ? bytes[i + 2] : 0;
        const unsigned int triple = (a << 16) | (b << 8) | c;

        encoded.push_back(alphabet[(triple >> 18) & 0x3F]);
        encoded.push_back(alphabet[(triple >> 12) & 0x3F]);
        encoded.push_back((i + 1 < bytes.size()) ? alphabet[(triple >> 6) & 0x3F] : '=');
        encoded.push_back((i + 2 < bytes.size()) ? alphabet[triple & 0x3F] : '=');
    }

    return encoded;
}

// Runs a fixed, read-only PowerShell query. -EncodedCommand avoids nested CMD/
// PowerShell quoting problems. PowerShell's native stderr redirection can emit
// progress records as #< CLIXML. Keep stderr separate (and discard that startup
// progress channel); expected query failures are caught and written as plain
// text to stdout by each query below.
string runPowerShell(const wstring& script) {
    static_assert(sizeof(wchar_t) == 2, "Windows wchar_t must be UTF-16.");

    const wstring fullScript =
        L"[Console]::OutputEncoding = New-Object System.Text.UTF8Encoding($false); "
        L"$OutputEncoding = New-Object System.Text.UTF8Encoding($false); "
        L"$ProgressPreference = 'SilentlyContinue'; " + script;

    vector<unsigned char> utf16le;
    utf16le.reserve(fullScript.size() * 2);
    for (wchar_t character : fullScript) {
        const unsigned int value = static_cast<unsigned int>(character);
        utf16le.push_back(static_cast<unsigned char>(value & 0xFF));
        utf16le.push_back(static_cast<unsigned char>((value >> 8) & 0xFF));
    }

    const string encodedScript = base64Encode(utf16le);
    const string command =
        "powershell.exe -NoLogo -NoProfile -NonInteractive -OutputFormat Text "
        "-EncodedCommand " + encodedScript + " 2>NUL";

    FILE* pipe = _popen(command.c_str(), "r");
    if (pipe == nullptr) {
        return "QUERY ERROR: Could not start powershell.exe.\n";
    }

    string output;
    char buffer[4096];
    while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
        output += buffer;
    }

    const int exitCode = _pclose(pipe);
    if (output.empty()) {
        output = "No output returned by PowerShell. The provider may be unavailable, "
                 "the device may not be present, or access may have been denied.\n";
    }

    if (exitCode != 0) {
        output += "\n[PowerShell process exit code: " + to_string(exitCode) + "]\n";
    }

    return output;
}

string wideToUtf8(const wchar_t* value) {
    if (value == nullptr || value[0] == L'\0') {
        return string();
    }

    const int required = WideCharToMultiByte(
        CP_UTF8, 0, value, -1, nullptr, 0, nullptr, nullptr
    );
    if (required <= 1) {
        return string();
    }

    string result(static_cast<size_t>(required), '\0');
    const int written = WideCharToMultiByte(
        CP_UTF8, 0, value, -1, result.data(), required, nullptr, nullptr
    );
    if (written <= 0) {
        return string();
    }

    if (!result.empty() && result.back() == '\0') {
        result.pop_back();
    }
    return result;
}

string adapterStatusDescription(IF_OPER_STATUS status) {
    switch (status) {
    case IfOperStatusUp: return "Up";
    case IfOperStatusDown: return "Down";
    case IfOperStatusTesting: return "Testing";
    case IfOperStatusUnknown: return "Unknown";
    case IfOperStatusDormant: return "Dormant";
    case IfOperStatusNotPresent: return "Not present";
    case IfOperStatusLowerLayerDown: return "Lower layer down";
    default: return "Other / unspecified";
    }
}

string getMacReport() {
    ULONG bufferSize = 16 * 1024;
    vector<unsigned char> buffer(bufferSize);
    ULONG flags = GAA_FLAG_INCLUDE_PREFIX | GAA_FLAG_INCLUDE_ALL_INTERFACES;

    ULONG result = GetAdaptersAddresses(
        AF_UNSPEC,
        flags,
        nullptr,
        reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()),
        &bufferSize
    );

    if (result == ERROR_BUFFER_OVERFLOW) {
        buffer.resize(bufferSize);
        result = GetAdaptersAddresses(
            AF_UNSPEC,
            flags,
            nullptr,
            reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()),
            &bufferSize
        );
    }

    if (result == ERROR_NO_DATA) {
        return "Windows reported no network adapters.\n";
    }
    if (result != NO_ERROR) {
        return "QUERY ERROR: GetAdaptersAddresses failed. Windows error: " +
               to_string(result) + "\n";
    }

    ostringstream report;
    unsigned int adapterCount = 0;

    auto* adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
    for (auto* adapter = adapters; adapter != nullptr; adapter = adapter->Next) {
        ++adapterCount;
        report << "Adapter #" << adapterCount << "\n";
        report << "Name: " << wideToUtf8(adapter->FriendlyName) << "\n";
        report << "Description: " << wideToUtf8(adapter->Description) << "\n";
        report << "DNS suffix: " << wideToUtf8(adapter->DnsSuffix) << "\n";
        report << "MAC address: ";

        if (adapter->PhysicalAddressLength == 0) {
            report << "Not provided by this adapter\n";
        } else {
            report << uppercase << hex << setfill('0');
            for (ULONG i = 0; i < adapter->PhysicalAddressLength; ++i) {
                if (i != 0) report << ':';
                report << setw(2)
                       << static_cast<unsigned int>(adapter->PhysicalAddress[i]);
            }
            report << dec << nouppercase << setfill(' ') << "\n";
        }

        report << "Operational status: "
               << adapterStatusDescription(adapter->OperStatus) << "\n";
        report << "Interface type (IANA): " << adapter->IfType << "\n";
        report << "IPv4 interface index: " << adapter->IfIndex << "\n";
        report << "IPv6 interface index: " << adapter->Ipv6IfIndex << "\n\n";
    }

    if (adapterCount == 0) {
        report << "No network adapters were returned by Windows.\n";
    } else {
        report << "Total adapters reported: " << adapterCount << "\n";
    }

    return report.str();
}

void addSection(ostringstream& report, const string& title, const string& body) {
    report << "\n============================================================\n";
    report << title << "\n";
    report << "============================================================\n";
    if (body.empty()) {
        report << "No data returned.\n";
    } else {
        report << body;
        if (body.back() != '\n') {
            report << '\n';
        }
    }
}

// Always replaces the previous log. A scan produces a fresh snapshot, not a
// growing history of possibly stale hardware values.
bool overwriteLog(const wchar_t* filename, const char* displayName, const string& title, const string& body) {
    const fs::path logPath = getProgramDirectory() / filename;
    ofstream file(logPath, ios::binary | ios::trunc);

    if (!file.is_open()) {
        return false;
    }

    file << "============================================================\r\n";
    file << title << " - " << getTimestamp() << "\r\n";
    file << "File: " << displayName << "\r\n";
    file << "============================================================\r\n\r\n";
    file.write(body.data(), static_cast<streamsize>(body.size()));
    if (body.empty() || body.back() != '\n') {
        file << '\n';
    }
    file.flush();
    return file.good();
}

wstring makeCimQuery(
    const wchar_t* className,
    const wchar_t* selectProperties,
    const wchar_t* emptyMessage
) {
    wstring script = L"try { $items = @(Get-CimInstance -ClassName '";
    script += className;
    script += L"' -ErrorAction Stop); if ($items.Count -eq 0) { '";
    script += emptyMessage;
    script += L"' } else { $items | Select-Object ";
    script += selectProperties;
    script += L" | Format-List | Out-String -Width 300 } } catch { 'QUERY FAILED: ' + $_.Exception.Message }";
    return script;
}

string collectHardwareReport(const string& macReport, bool elevated) {
    ostringstream report;

    addSection(report, "SCAN / PERMISSIONS", elevated
        ? "Administrator elevation: YES\nAll read-only queries will be attempted.\n"
        : "Administrator elevation: NO\n"
          "Most read-only hardware queries are attempted without elevation. Some Windows providers, "
          "TPM details, firmware data, or drive information may return Access Denied or be unavailable. "
          "If the TPM section reports Access Denied, rerun the program using Run as administrator. "
          "The rest of the scan does not require elevation merely to be attempted.\n");

    addSection(report, "MOTHERBOARD", runPowerShell(makeCimQuery(
        L"Win32_BaseBoard",
        L"Manufacturer,Product,Version,SerialNumber,Tag,HostingBoard,PoweredOn",
        L"No motherboard information was returned by Win32_BaseBoard."
    )));

    addSection(report, "BIOS / FIRMWARE", runPowerShell(makeCimQuery(
        L"Win32_BIOS",
        L"Manufacturer,Name,SMBIOSBIOSVersion,Version,SerialNumber,ReleaseDate,SMBIOSPresent,BIOSVersion",
        L"No BIOS information was returned by Win32_BIOS."
    )));

    addSection(report, "SYSTEM / SMBIOS UUID", runPowerShell(makeCimQuery(
        L"Win32_ComputerSystemProduct",
        L"Vendor,Name,Version,IdentifyingNumber,UUID,SKUNumber",
        L"No system product / SMBIOS UUID information was returned."
    )));

    addSection(report, "SYSTEM MODEL / MEMORY", runPowerShell(makeCimQuery(
        L"Win32_ComputerSystem",
        L"Name,Manufacturer,Model,SystemType,Domain,TotalPhysicalMemory,NumberOfProcessors,HypervisorPresent",
        L"No computer-system information was returned."
    )));

    addSection(report, "STORAGE DRIVES (HDD / SSD / NVME)", runPowerShell(makeCimQuery(
        L"Win32_DiskDrive",
        L"Model,SerialNumber,FirmwareRevision,MediaType,InterfaceType,PNPDeviceID,DeviceID,Size,Status,Partitions",
        L"No physical disk-drive information was returned."
    )));

    addSection(report, "PHYSICAL DISKS (STORAGE PROVIDER)", runPowerShell(
        L"try { $items = @(Get-PhysicalDisk -ErrorAction Stop); "
        L"if ($items.Count -eq 0) { 'No physical disks were returned by the Storage provider.' } "
        L"else { $items | Select-Object FriendlyName,SerialNumber,UniqueId,MediaType,BusType,HealthStatus,OperationalStatus,Size,FirmwareVersion | Format-List | Out-String -Width 300 } "
        L"} catch { 'Storage provider query unavailable or failed: ' + $_.Exception.Message }"
    ));

    addSection(report, "WINDOWS VOLUME IDs / SERIALS", runPowerShell(makeCimQuery(
        L"Win32_LogicalDisk",
        L"DeviceID,VolumeName,FileSystem,VolumeSerialNumber,DriveType,Size,FreeSpace",
        L"No logical disk / volume information was returned."
    )));

    addSection(report, "VOLUME DETAILS (STORAGE PROVIDER)", runPowerShell(
        L"try { $items = @(Get-Volume -ErrorAction Stop); "
        L"if ($items.Count -eq 0) { 'No volumes were returned by the Storage provider.' } "
        L"else { $items | Select-Object DriveLetter,FileSystemLabel,FileSystem,UniqueId,Path,Size,SizeRemaining,HealthStatus,OperationalStatus | Format-List | Out-String -Width 300 } "
        L"} catch { 'Volume provider query unavailable or failed: ' + $_.Exception.Message }"
    ));

    addSection(report, "CPU / PROCESSOR", runPowerShell(makeCimQuery(
        L"Win32_Processor",
        L"Name,Manufacturer,ProcessorId,DeviceID,NumberOfCores,NumberOfLogicalProcessors,MaxClockSpeed,CurrentClockSpeed,SocketDesignation,Architecture",
        L"No processor information was returned."
    )));

    addSection(report, "RAM MODULES", runPowerShell(makeCimQuery(
        L"Win32_PhysicalMemory",
        L"BankLabel,DeviceLocator,Manufacturer,PartNumber,SerialNumber,Capacity,Speed,ConfiguredClockSpeed,SMBIOSMemoryType,MemoryType",
        L"No physical-memory module information was returned."
    )));

    addSection(report, "GPU / GRAPHICS ADAPTERS", runPowerShell(makeCimQuery(
        L"Win32_VideoController",
        L"Name,AdapterCompatibility,VideoProcessor,PNPDeviceID,DeviceID,DriverVersion,DriverDate,AdapterRAM,CurrentHorizontalResolution,CurrentVerticalResolution,Status",
        L"No graphics-adapter information was returned."
    )));

    addSection(report, "TPM / SECURITY DEVICE STATUS", runPowerShell(
        L"'--- Windows Get-Tpm cmdlet ---'; "
        L"$getTpm = Get-Command -Name Get-Tpm -ErrorAction SilentlyContinue; "
        L"if ($null -eq $getTpm) { 'Get-Tpm is unavailable (TrustedPlatformModule module/cmdlet not installed or not exposed in this session).' } "
        L"else { try { $tpmInfo = Get-Tpm -ErrorAction Stop; if ($null -eq $tpmInfo) { 'Get-Tpm returned no TPM object.' } "
        L"else { $tpmInfo | Select-Object TpmPresent,TpmReady,TpmEnabled,TpmActivated,TpmOwned,RestartPending,ManufacturerId,ManufacturerIdTxt,ManufacturerVersion,ManufacturerVersionFull20,AutoProvisioning,LockedOut,LockoutCount,LockoutMax,LockoutHealTime | Format-List | Out-String -Width 300 } "
        L"} catch { 'Get-Tpm query failed: ' + $_.Exception.Message } }; "
        L"'--- Win32_Tpm CIM/WMI fallback ---'; "
        L"try { $tpmCim = @(Get-CimInstance -Namespace 'root/CIMV2/Security/MicrosoftTpm' -ClassName 'Win32_Tpm' -ErrorAction Stop); "
        L"if ($tpmCim.Count -eq 0) { 'Windows reported no TPM through Win32_Tpm.' } "
        L"else { $tpmCim | Select-Object SpecVersion,ManufacturerId,ManufacturerVersion,IsEnabled_InitialValue,IsActivated_InitialValue,IsOwned_InitialValue,PhysicalPresenceVersionInfo | Format-List | Out-String -Width 300 } "
        L"} catch { 'Win32_Tpm query failed (possibly unavailable or access denied): ' + $_.Exception.Message }"
    ));

    addSection(report, "WINDOWS / SYSTEM IDENTIFIERS", runPowerShell(
        L"'--- Machine GUID ---'; "
        L"try { $guid = (Get-ItemProperty -Path 'HKLM:\\SOFTWARE\\Microsoft\\Cryptography' -Name 'MachineGuid' -ErrorAction Stop).MachineGuid; "
        L"if ($guid) { $guid } else { 'MachineGuid value was empty.' } } catch { 'MachineGuid query failed: ' + $_.Exception.Message }; "
        L"'--- Windows installation / build details ---'; "
        L"try { $os = Get-CimInstance -ClassName Win32_OperatingSystem -ErrorAction Stop; "
        L"$os | Select-Object Caption,Version,BuildNumber,OSArchitecture,InstallDate,LastBootUpTime,SerialNumber,WindowsDirectory,SystemDrive | Format-List | Out-String -Width 300 } "
        L"catch { 'Operating-system query failed: ' + $_.Exception.Message }; "
        L"'--- Windows registry version details ---'; "
        L"try { Get-ItemProperty -Path 'HKLM:\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion' -ErrorAction Stop | "
        L"Select-Object ProductName,DisplayVersion,CurrentBuild,UBR,ProductId,InstallDate | Format-List | Out-String -Width 300 } "
        L"catch { 'Windows registry query failed: ' + $_.Exception.Message }"
    ));

    addSection(report, "SECURE BOOT STATUS", runPowerShell(
        L"try { $secureBoot = Confirm-SecureBootUEFI -ErrorAction Stop; 'Secure Boot enabled: ' + $secureBoot } "
        L"catch { 'Secure Boot status unavailable: ' + $_.Exception.Message + ' (This can be normal on legacy BIOS systems or unsupported firmware.)' }"
    ));

    addSection(report, "NETWORK ADAPTERS / MAC ADDRESSES", macReport);

    return report.str();
}

void pauseScreen() {
    resetColor();
    cout << "\n\nPress any key to return to the menu...";
    _getch();
}

void checkFullHWID() {
    system("cls");
    setRed();
    cout << "================ FULL HWID SCAN ================\n";
    cout << "Collecting locally available hardware and system information...\n";

    const bool elevated = isRunningElevated();
    if (!elevated) {
        cout << "\n[!] WARNING: Not running as Administrator.\n";
        cout << "    Basic read-only scans will still run. Some TPM/provider/firmware data\n";
        cout << "    may be unavailable; rerun as Administrator if the TPM query says\n";
        cout << "    Access Denied. No TPM keys or authorization secrets are collected.\n\n";
    } else {
        cout << "\n[+] Running with Administrator privileges.\n\n";
    }

    // Query adapters once and use the exact same result for both reports/logs.
    const string macReport = getMacReport();
    const string fullReport = collectHardwareReport(macReport, elevated);
    cout << fullReport;

    const bool savedHWID = overwriteLog(L"hwid.txt", "hwid.txt", "FULL HWID INVENTORY", fullReport);
    const bool savedMAC = overwriteLog(L"mac.txt", "mac.txt", "NETWORK ADAPTER MAC ADDRESSES", macReport);

    cout << "\n-------------------------------------------------\n";
    if (savedHWID) {
        cout << "[+] Replaced old hwid.txt with the latest scan.\n";
    } else {
        cout << "[-] Could not write hwid.txt. Check folder permissions / file lock.\n";
    }
    if (savedMAC) {
        cout << "[+] Replaced old mac.txt with the latest scan.\n";
    } else {
        cout << "[-] Could not write mac.txt. Check folder permissions / file lock.\n";
    }

    pauseScreen();
}

void checkMACOnly() {
    system("cls");
    setRed();
    cout << "================ MAC ADDRESS SCAN ================\n\n";

    const string report = getMacReport();
    cout << report;

    if (overwriteLog(L"mac.txt", "mac.txt", "NETWORK ADAPTER MAC ADDRESSES", report)) {
        cout << "\n[+] Replaced old mac.txt with the latest scan.\n";
    } else {
        cout << "\n[-] Could not write mac.txt. Check folder permissions / file lock.\n";
    }

    pauseScreen();
}

void showMenu() {
    while (true) {
        system("cls");
        setRed();

        cout << "================================================\n";
        cout << "               foxed's hwid checker             \n";
        cout << "================================================\n\n";
        cout << "[1] Full HWID scan\n";
        cout << "[2] Check MAC addresses\n";
        cout << "[3] Exit\n\n";
        cout << "Select an option: ";

        resetColor();
        string choice;
        getline(cin, choice);

        if (choice == "1") {
            checkFullHWID();
        } else if (choice == "2") {
            checkMACOnly();
        } else if (choice == "3") {
            system("cls");
            setRed();
            cout << "Exiting foxed's hwid checker...\n";
            resetColor();
            break;
        } else {
            setRed();
            cout << "\nInvalid option. Choose 1, 2, or 3.";
            resetColor();
            Sleep(1000);
        }
    }
}

} // namespace

int main() {
    SetConsoleTitleW(L"foxed's hwid checker");
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);

    showMenu();
    return 0;
}
