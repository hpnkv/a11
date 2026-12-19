// Copyright 2026 The A11 Authors
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#include <winsock2.h>

#include "a11/io/internal/windows_path.h"
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {
int Run(const std::vector<std::string>& arguments) {
  if (arguments.size() < 2) {
    return 1;
  }
  const auto& mode = arguments[1];
#if defined(_WIN32)
  if (mode == "win32k-runtime") {
    HDC context = CreateCompatibleDC(nullptr);
    if (context == nullptr) {
      return 13;
    }
    return DeleteDC(context) ? 0 : 1;
  }
#endif
  if (mode == "connect-loopback" && arguments.size() == 3) {
    char* end = nullptr;
    const unsigned long port = std::strtoul(arguments[2].c_str(), &end, 10);
    if (port == 0 || port > 65535 || *end != '\0') {
      return 1;
    }
#if defined(_WIN32)
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
      return 1;
    }
    const SOCKET connection = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    u_long nonblocking = 1;
    const bool configured = ioctlsocket(connection, FIONBIO, &nonblocking) == 0;
#else
    const int connection = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    const int flags = fcntl(connection, F_GETFL);
    const bool configured =
        flags >= 0 && fcntl(connection, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(static_cast<unsigned short>(port));
    bool connected =
        configured &&
        connect(connection, reinterpret_cast<const sockaddr*>(&address),
                sizeof(address)) == 0;
#if defined(_WIN32)
    const int connect_error = connected ? 0 : WSAGetLastError();
    const bool pending =
        connect_error == WSAEWOULDBLOCK || connect_error == WSAEINPROGRESS;
#else
    const bool pending =
        !connected && (errno == EINPROGRESS || errno == EAGAIN);
#endif
    if (configured && !connected && pending) {
      fd_set writable;
      FD_ZERO(&writable);
      FD_SET(connection, &writable);
      fd_set failed = writable;
      timeval timeout{1, 0};
#if defined(_WIN32)
      const int ready = select(0, nullptr, &writable, &failed, &timeout);
      int size = sizeof(int);
#else
      const int ready =
          select(connection + 1, nullptr, &writable, &failed, &timeout);
      socklen_t size = sizeof(int);
#endif
      int error = 0;
      connected = ready > 0 && FD_ISSET(connection, &writable) &&
                  getsockopt(connection, SOL_SOCKET, SO_ERROR,
                             reinterpret_cast<char*>(&error), &size) == 0 &&
                  error == 0;
    }
#if defined(_WIN32)
    closesocket(connection);
    WSACleanup();
#else
    close(connection);
#endif
    if (!configured) {
      return 1;
    }
    return connected ? 0 : 13;
  }
  if ((mode == "read-file" || mode == "write-file") && arguments.size() == 3) {
    const auto path = std::filesystem::u8path(arguments[2]);
    if (mode == "write-file") {
      std::ofstream output(path, std::ios::binary);
      output << "written";
      output.close();
      return output ? 0 : 13;
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
      return 13;
    }
    std::string bytes((std::istreambuf_iterator<char>(input)), {});
    std::fwrite(bytes.data(), 1, bytes.size(), stdout);
    return 0;
  }
  if (mode == "pty-probe") {
    const auto print_size = []() {
#if defined(_WIN32)
      HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
      DWORD console_mode = 0;
      const int is_tty = GetConsoleMode(out, &console_mode) != 0 ? 1 : 0;
      CONSOLE_SCREEN_BUFFER_INFO info{};
      int cols = 0;
      int rows = 0;
      if (GetConsoleScreenBufferInfo(out, &info) != 0) {
        cols = static_cast<int>(info.srWindow.Right - info.srWindow.Left + 1);
        rows = static_cast<int>(info.srWindow.Bottom - info.srWindow.Top + 1);
      }
      std::printf("SIZE:%dx%d TTY:%d CTTY:%d\n", cols, rows, is_tty, is_tty);
#else
      const int is_tty =
          (::isatty(STDIN_FILENO) != 0 && ::isatty(STDOUT_FILENO) != 0) ? 1 : 0;
      const int tty_fd = ::open("/dev/tty", O_RDWR);
      const int has_ctty = tty_fd >= 0 ? 1 : 0;
      if (tty_fd >= 0) {
        ::close(tty_fd);
      }
      winsize ws{};
      int cols = 0;
      int rows = 0;
      if (::ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0) {
        cols = ws.ws_col;
        rows = ws.ws_row;
      }
      std::printf("SIZE:%dx%d TTY:%d CTTY:%d\n", cols, rows, is_tty, has_ctty);
#endif
      std::fflush(stdout);
    };
    print_size();
    char line[1024];
    while (std::fgets(line, sizeof(line), stdin) != nullptr) {
      std::string text(line);
      while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
        text.pop_back();
      }
      if (text == "size") {
        print_size();
      } else if (text.rfind("echo ", 0) == 0) {
        std::printf("ECHO:%s\n", text.substr(5).c_str());
        std::fflush(stdout);
      } else if (text == "quit") {
        return 5;
      }
    }
    return 0;
  }
  if (mode == "echo") {
    std::fwrite("error", 1, 5, stderr);
    std::fflush(stderr);
    std::vector<char> bytes(32768);
    for (;;) {
      const size_t count = std::fread(bytes.data(), 1, bytes.size(), stdin);
      if (count == 0) {
        return std::ferror(stdin) == 0 ? 7 : 1;
      }
      if (std::fwrite(bytes.data(), 1, count, stdout) != count) {
        return 2;
      }
      std::fflush(stdout);
    }
  }
  if (mode == "arguments") {
    for (size_t i = 2; i < arguments.size(); ++i) {
      std::printf("%zu:", arguments[i].size());
      std::fwrite(arguments[i].data(), 1, arguments[i].size(), stdout);
    }
    return 0;
  }
  if (mode == "environment" || mode == "launch-context") {
    if (arguments.size() != 3) {
      return 1;
    }
#if defined(_WIN32)
    const auto key = a11::io::internal::ToWindowsPath(arguments[2]);
    if (!key.ok()) {
      return 1;
    }
    std::wstring value(32768, L'\0');
    const DWORD count = GetEnvironmentVariableW(
        key->c_str(), value.data(), static_cast<DWORD>(value.size()));
    if (count >= value.size()) {
      return 1;
    }
    value.resize(count);
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD console_mode = 0;
    if (GetConsoleMode(out, &console_mode) != 0) {
      DWORD written = 0;
      WriteConsoleW(out, value.data(), static_cast<DWORD>(value.size()),
                    &written, nullptr);
    } else {
      const auto text = a11::io::internal::FromWindowsPath(value);
      if (!text.ok()) {
        return 1;
      }
      std::fwrite(text->data(), 1, text->size(), stdout);
    }
#else
    const char* value = std::getenv(arguments[2].c_str());
    if (value != nullptr) {
      std::fwrite(value, 1, std::char_traits<char>::length(value), stdout);
    }
#endif
    if (mode != "launch-context") {
      return 0;
    }
    std::fputc(':', stdout);
  }
  if (mode == "cwd" || mode == "launch-context") {
    std::error_code error;
    const auto path = std::filesystem::current_path(error).u8string();
    if (error) {
      return 1;
    }
    std::fwrite(path.data(), 1, path.size(), stdout);
    if (mode == "launch-context") {
      std::fputc('\n', stdout);
    }
    return 0;
  }
  if (mode == "saturate") {
    const std::string bytes(65536, 'x');
    std::thread errors([&] {
      for (int i = 0; i < 64; ++i) {
        std::fwrite(bytes.data(), 1, bytes.size(), stderr);
      }
    });
    for (int i = 0; i < 64; ++i) {
      std::fwrite(bytes.data(), 1, bytes.size(), stdout);
    }
    errors.join();
    return 0;
  }
  if (mode == "noisy-stdout") {
    const std::string line = "line\n";
    for (int i = 0; i < 1024 * 1024; ++i) {
      std::fwrite(line.data(), 1, line.size(), stdout);
    }
    std::fflush(stdout);
    std::this_thread::sleep_for(std::chrono::minutes(2));
    return 0;
  }
  if (mode == "closed-streams") {
    std::fclose(stdout);
    std::fclose(stderr);
  }
  if (mode == "tree" || mode == "tree-wait") {
#if defined(_WIN32)
    const auto program = a11::io::internal::ToWindowsPath(arguments[0]);
    if (!program.ok()) {
      return 1;
    }
    std::wstring command = L"\"" + *program + L"\" sleep";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child{};
    if (!CreateProcessW(program->c_str(), command.data(), nullptr, nullptr,
                        TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &startup,
                        &child)) {
      std::fprintf(stderr, "Create descendant failed: %lu\n", GetLastError());
      return 2;
    }
    CloseHandle(child.hThread);
    CloseHandle(child.hProcess);
    std::printf("%lu\n", child.dwProcessId);
#else
    const pid_t child = ::fork();
    if (child < 0) {
      return 2;
    }
    if (child == 0) {
      ::execl(arguments[0].c_str(), arguments[0].c_str(), "sleep", nullptr);
      _exit(127);
    }
    std::printf("%d\n", static_cast<int>(child));
#endif
    std::fflush(stdout);
    if (mode == "tree") {
      return 0;
    }
  }
  if (mode == "sleep" || mode == "closed-streams" || mode == "tree-wait") {
    std::this_thread::sleep_for(std::chrono::minutes(2));
    return 0;
  }
  return 1;
}
}  // namespace

#if defined(_WIN32)
int wmain(int argc, wchar_t** argv) {
  _setmode(_fileno(stdin), _O_BINARY);
  _setmode(_fileno(stdout), _O_BINARY);
  _setmode(_fileno(stderr), _O_BINARY);
  std::vector<std::string> arguments;
  for (int i = 0; i < argc; ++i) {
    auto text = a11::io::internal::FromWindowsPath(argv[i]);
    if (!text.ok()) {
      return 1;
    }
    arguments.push_back(std::move(*text));
  }
  return Run(arguments);
}
#else
int main(int argc, char** argv) {
  return Run(std::vector<std::string>(argv, argv + argc));
}
#endif
