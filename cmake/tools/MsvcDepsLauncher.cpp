#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>

// Normalize cl's localized include prefix before Ninja parses it. Keep the
// compiler's status and argument vector, and emit UTF-8 dependency paths.
static std::wstring quote(const wchar_t *argument)
{
    std::wstring result = L"\"";
    size_t slashes = 0;
    for (const wchar_t *p = argument; *p; ++p) {
        if (*p == L'\\') { ++slashes; continue; }
        result.append(*p == L'"' ? 2 * slashes + 1 : slashes, L'\\');
        result += *p;
        slashes = 0;
    }
    result.append(2 * slashes, L'\\');
    return result + L'"';
}

static std::string utf8(const std::string &input)
{
    if (input.empty() || GetACP() == CP_UTF8) return input;
    int count = MultiByteToWideChar(GetACP(), 0, input.data(), int(input.size()), nullptr, 0);
    if (count <= 0) return input;
    std::wstring wide(size_t(count), L'\0');
    MultiByteToWideChar(GetACP(), 0, input.data(), int(input.size()), wide.data(), count);
    count = WideCharToMultiByte(CP_UTF8, 0, wide.data(), int(wide.size()), nullptr, 0, nullptr, nullptr);
    std::string output(size_t(count), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), int(wide.size()), output.data(), count, nullptr, nullptr);
    return output;
}

int wmain(int argc, wchar_t **argv)
{
    if (argc < 5 || std::wstring(argv[1]) != L"--prefix-file" || std::wstring(argv[3]) != L"--")
        return 127;
    std::ifstream source(argv[2], std::ios::binary);
    const std::string prefix((std::istreambuf_iterator<char>(source)), {});
    if (!source || prefix.empty()) { std::cerr << "Missing MSVC include prefix\n"; return 127; }
    std::wstring command;
    for (int i = 4; i < argc; ++i) {
        if (i > 4) command += L' ';
        command += quote(argv[i]);
    }
    SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE reader = nullptr, writer = nullptr;
    if (!CreatePipe(&reader, &writer, &security, 0)) return 127;
    SetHandleInformation(reader, HANDLE_FLAG_INHERIT, 0);
    HANDLE input = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        &security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = input;
    startup.hStdOutput = startup.hStdError = writer;
    PROCESS_INFORMATION process{};
    SetEnvironmentVariableW(L"VSLANG", L"1033");
    const BOOL started = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE,
        CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process);
    const DWORD error = GetLastError();
    CloseHandle(writer);
    if (input != INVALID_HANDLE_VALUE) CloseHandle(input);
    if (!started) {
        CloseHandle(reader);
        std::cerr << "Cannot start MSVC compiler, error " << error << '\n';
        return 127;
    }
    auto emit = [&](std::string line) {
        // The /EP probe may emit UTF-8 while /c under CREATE_NO_WINDOW
        // uses the system code page. Accept both probe encodings.
        constexpr const char *ninja_prefix = "Note: including file: ";
        if (line.compare(0, prefix.size(), prefix) == 0)
            line.replace(0, prefix.size(), ninja_prefix);
        std::string output = utf8(line);
        if (output.compare(0, prefix.size(), prefix) == 0)
            output.replace(0, prefix.size(), ninja_prefix);
        DWORD written = 0;
        const HANDLE destination = GetStdHandle(STD_OUTPUT_HANDLE);
        size_t offset = 0;
        while (offset < output.size()) {
            if (!WriteFile(destination, output.data() + offset, DWORD(output.size() - offset), &written, nullptr) || written == 0)
                break;
            offset += written;
        }
    };
    std::string pending;
    char buffer[8192];
    DWORD read = 0;
    while (ReadFile(reader, buffer, sizeof(buffer), &read, nullptr) && read) {
        pending.append(buffer, read);
        size_t begin = 0, end;
        while ((end = pending.find('\n', begin)) != std::string::npos) {
            emit(pending.substr(begin, end - begin + 1));
            begin = end + 1;
        }
        pending.erase(0, begin);
    }
    if (!pending.empty()) emit(pending);
    CloseHandle(reader);
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD result = 127;
    GetExitCodeProcess(process.hProcess, &result);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return int(result);
}
