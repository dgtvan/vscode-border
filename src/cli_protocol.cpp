#include "cli_protocol.h"

#include "text_util.h"

#include <sddl.h>

#include <cstdio>
#include <sstream>

const wchar_t* const kCliProtocolVersion = L"1";

namespace {

// Escaped so one field is always one line: a path or a purpose string
// carrying a newline would otherwise decode as extra fields.
std::string Escape(const std::wstring& value) {
    std::string utf8 = WideToUtf8(value), out;
    for (char c : utf8) {
        if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else out += c;
    }
    return out;
}

std::wstring Unescape(const std::string& value) {
    std::string out;
    for (size_t i = 0; i < value.size(); ++i) {
        if (value[i] != '\\' || i + 1 == value.size()) { out += value[i]; continue; }
        char next = value[++i];
        out += next == 'n' ? '\n' : next == 'r' ? '\r' : next;
    }
    return Utf8ToWide(out);
}

std::vector<std::string> Lines(const std::string& text) {
    std::vector<std::string> lines;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
    }
    return lines;
}

}  // namespace

std::wstring CliRequest::Get(const std::wstring& name, const std::wstring& fallback) const {
    for (const auto& arg : args) if (arg.first == name) return arg.second;
    return fallback;
}

bool CliRequest::Has(const std::wstring& name) const {
    for (const auto& arg : args) if (arg.first == name) return true;
    return false;
}

bool CliRequest::Flag(const std::wstring& name) const {
    if (!Has(name)) return false;
    std::wstring value = Get(name);
    return value != L"0" && value != L"false";
}

std::wstring CliPipeName() {
    const std::wstring prefix = L"\\\\.\\pipe\\vscode_border.cli.";
    HANDLE token = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        DWORD size = 0;
        GetTokenInformation(token, TokenUser, nullptr, 0, &size);
        std::vector<BYTE> buffer(size ? size : 1);
        if (size && GetTokenInformation(token, TokenUser, buffer.data(), size, &size)) {
            LPWSTR text = nullptr;
            if (ConvertSidToStringSidW(((TOKEN_USER*)buffer.data())->User.Sid, &text)) {
                std::wstring name = prefix + text;
                LocalFree(text);
                CloseHandle(token);
                return name;
            }
        }
        CloseHandle(token);
    }
    wchar_t user[256] = {};
    DWORD count = 256;
    if (GetUserNameW(user, &count) && user[0]) return prefix + L"user." + user;
    return prefix + L"default";
}

std::string EncodeCliRequest(const CliRequest& request) {
    std::string text = "version=" + WideToUtf8(kCliProtocolVersion) + "\n";
    text += "verb=" + Escape(request.verb) + "\n";
    for (const auto& arg : request.args) text += Escape(arg.first) + "=" + Escape(arg.second) + "\n";
    return text;
}

bool DecodeCliRequest(const std::string& text, CliRequest& out) {
    out = CliRequest();
    bool versionSeen = false;
    for (const std::string& line : Lines(text)) {
        if (line.empty()) continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) return false;
        std::wstring name = Unescape(line.substr(0, eq)), value = Unescape(line.substr(eq + 1));
        if (name == L"version") {
            if (value != kCliProtocolVersion) return false;
            versionSeen = true;
        } else if (name == L"verb") {
            out.verb = value;
        } else {
            out.args.push_back({name, value});
        }
    }
    return versionSeen && !out.verb.empty();
}

// Status line, then the JSON's length in bytes on its own line, then that
// many bytes of JSON, then the text rendering as the remainder. Length-
// prefixing the JSON is what lets the text part hold anything at all --
// blank lines, braces, a window title -- with no delimiter to collide with.
std::string EncodeCliResponse(const CliResponse& response) {
    char numbers[32] = {};
    snprintf(numbers, sizeof(numbers), "%d", response.code);
    std::string out = response.code == kCliOk ? std::string("ok")
                                              : "error " + std::string(numbers) + " " + Escape(response.message);
    snprintf(numbers, sizeof(numbers), "%zu", response.json.size());
    return out + "\n" + numbers + "\n" + response.json + response.text;
}

bool DecodeCliResponse(const std::string& text, CliResponse& out) {
    out = CliResponse();
    size_t statusEnd = text.find('\n');
    if (statusEnd == std::string::npos) return false;
    std::string status = text.substr(0, statusEnd);
    if (!status.empty() && status.back() == '\r') status.pop_back();
    size_t lengthEnd = text.find('\n', statusEnd + 1);
    if (lengthEnd == std::string::npos) return false;
    size_t length = (size_t)strtoull(text.c_str() + statusEnd + 1, nullptr, 10);
    if (lengthEnd + 1 + length > text.size()) return false;
    out.json = text.substr(lengthEnd + 1, length);
    out.text = text.substr(lengthEnd + 1 + length);
    if (status == "ok") return true;
    if (status.rfind("error ", 0) != 0) return false;
    size_t codeStart = 6, codeEnd = status.find(' ', codeStart);
    if (codeEnd == std::string::npos) return false;
    out.code = atoi(status.substr(codeStart, codeEnd - codeStart).c_str());
    out.message = Unescape(status.substr(codeEnd + 1));
    if (out.code == kCliOk) out.code = kCliUnavailable; // "error" with code 0 is nonsense
    return true;
}

bool CliSendRequest(const std::string& request, DWORD timeoutMs, std::string& outReply, int& outCode,
                    std::wstring& outError) {
    outReply.clear();
    outCode = kCliUnavailable;
    std::wstring name = CliPipeName();
    ULONGLONG deadline = GetTickCount64() + timeoutMs;
    HANDLE pipe = INVALID_HANDLE_VALUE;
    for (;;) {
        pipe = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (pipe != INVALID_HANDLE_VALUE) break;
        DWORD error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) {
            outCode = kCliNotRunning;
            outError = L"vscode_border.exe isn't running (no CLI pipe). Start it and try again.";
            return false;
        }
        // ERROR_PIPE_BUSY: every server instance is mid-request. Wait for one.
        ULONGLONG now = GetTickCount64();
        if (error != ERROR_PIPE_BUSY || now >= deadline) {
            outError = L"couldn't connect to vscode_border.exe (error " + std::to_wstring(error) + L")";
            return false;
        }
        if (!WaitNamedPipeW(name.c_str(), (DWORD)(deadline - now))) {
            outError = L"vscode_border.exe is busy and didn't free a CLI connection in time";
            return false;
        }
    }

    DWORD written = 0;
    bool ok = WriteFile(pipe, request.data(), (DWORD)request.size(), &written, nullptr) && written == request.size();
    if (ok) ok = FlushFileBuffers(pipe) != 0;
    // The server closes its end once the whole reply is written, which is
    // what ends this read -- so a reply is never cut short by a size guess.
    if (ok) {
        char buffer[4096];
        DWORD read = 0;
        for (;;) {
            if (!ReadFile(pipe, buffer, sizeof(buffer), &read, nullptr)) {
                DWORD error = GetLastError();
                if (error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED) break;
                ok = false;
                break;
            }
            if (!read) break;
            outReply.append(buffer, read);
        }
    }
    CloseHandle(pipe);
    if (!ok) {
        outError = L"the CLI connection to vscode_border.exe failed (error " + std::to_wstring(GetLastError()) + L")";
        return false;
    }
    if (outReply.empty()) {
        outError = L"vscode_border.exe closed the CLI connection without answering";
        return false;
    }
    outCode = kCliOk;
    return true;
}

std::string JsonString(const std::wstring& value) {
    std::string utf8 = WideToUtf8(value), out = "\"";
    for (unsigned char c : utf8) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char escape[8] = {};
                    snprintf(escape, sizeof(escape), "\\u%04x", c);
                    out += escape;
                } else {
                    out += (char)c;
                }
        }
    }
    return out + "\"";
}

std::string JsonBool(bool value) { return value ? "true" : "false"; }

std::string JsonField(const wchar_t* name, const std::wstring& value) {
    return JsonString(name) + ": " + JsonString(value);
}

std::string JsonRaw(const wchar_t* name, const std::string& encoded) {
    return JsonString(name) + ": " + encoded;
}

std::string JsonObject(const std::vector<std::string>& members) {
    std::string out = "{";
    for (size_t i = 0; i < members.size(); ++i) out += (i ? ", " : "") + members[i];
    return out + "}";
}

std::string JsonArray(const std::vector<std::string>& items) {
    std::string out = "[";
    for (size_t i = 0; i < items.size(); ++i) out += (i ? ", " : "") + items[i];
    return out + "]";
}

std::wstring CliAbsolutePath(const std::wstring& path) {
    if (path.empty()) return path;
    std::vector<wchar_t> full(32768, 0);
    DWORD written = GetFullPathNameW(path.c_str(), (DWORD)full.size(), full.data(), nullptr);
    if (!written || written >= full.size()) return path;
    std::wstring out = full.data();
    while (out.size() > 3 && (out.back() == L'\\' || out.back() == L'/')) out.pop_back();
    return out;
}
