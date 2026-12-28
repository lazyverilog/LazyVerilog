// The server ends when its client does, however the client ends.
//
// A client that is killed sends no `exit`.  Its end of the pipes closes, and the
// server reads the end of its input -- unless another process holds a copy of
// that end.  Then only the process id of `initialize` tells that the client is
// gone.  Servers that missed it stayed for days, each with its index.
//
// Each case starts a client process, which starts the server, and kills it.
// This process holds the pipe ends the case asks for.  The server alone keeps
// the write end of `alive` open, so its end is the end of that pipe.

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

using namespace std::chrono_literals;

struct Pipe {
    int read_end{-1};
    int write_end{-1};
    Pipe() {
        int ends[2];
        if (pipe(ends) != 0) {
            std::perror("pipe");
            std::exit(2);
        }
        read_end = ends[0];
        write_end = ends[1];
        for (const int fd : ends)
            fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
};

void send(int fd, const std::string& body) {
    const std::string message = "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    for (size_t sent = 0; sent < message.size();) {
        const ssize_t n = write(fd, message.data() + sent, message.size() - sent);
        if (n < 0)
            _exit(3);
        sent += static_cast<size_t>(n);
    }
}

/// Reads what the server has to say after `initialize`, until it is silent: one
/// that still writes when its client is killed ends by the broken pipe.
void receive(int fd) {
    char bytes[4096];
    if (read(fd, bytes, sizeof bytes) <= 0)
        _exit(3);
    for (pollfd p{fd, POLLIN, 0}; poll(&p, 1, 700) == 1;)
        if (read(fd, bytes, sizeof bytes) <= 0)
            _exit(3);
}

struct Case {
    std::string name;
    bool hold_input{false};
    bool hold_output{false};
    bool ask_much{false};      // more replies than the output pipe takes
    bool other_process{false}; // `processId` names a process that is no client
    bool unreaped{false};      // stays a zombie, as under a container's idle PID 1
};

/// The client: starts the server, talks to it, waits to be killed.
[[noreturn]] void run_client(const char* server, const Case& c, pid_t other, const Pipe& in, const Pipe& out,
                             const Pipe& alive, const Pipe& ready) {
    const pid_t child = fork();
    if (child == 0) {
        dup2(in.read_end, STDIN_FILENO);
        dup2(out.write_end, STDOUT_FILENO);
        dup2(open("/dev/null", O_WRONLY), STDERR_FILENO);
        fcntl(alive.write_end, F_SETFD, 0);
        execl(server, server, "--implicit-project=off", static_cast<char*>(nullptr));
        _exit(127);
    }
    close(alive.write_end);
    close(in.read_end);
    close(out.write_end);
    send(in.write_end, R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"processId":)" +
                           std::to_string(c.other_process ? other : getpid()) + R"(,"capabilities":{}}})");
    receive(out.read_end);
    if (c.ask_much) {
        std::string text = "module m;\\n";
        for (int i = 0; i < 3000; ++i)
            text += "  logic [7:0] signal_" + std::to_string(i) + ";\\n";
        text += "endmodule\\n";
        send(in.write_end, R"({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{)"
                           R"("uri":"file:///tmp/client_death.sv","languageId":"systemverilog","version":1,"text":")" +
                               text + R"("}}})");
        for (int id = 2; id < 6; ++id)
            send(in.write_end, R"({"jsonrpc":"2.0","id":)" + std::to_string(id) +
                                   R"(,"method":"textDocument/documentSymbol","params":{"textDocument":{)"
                                   R"("uri":"file:///tmp/client_death.sv"}}})");
    }
    if (write(ready.write_end, &child, sizeof child) != sizeof child)
        _exit(3);
    for (;;)
        pause();
}

/// Whether the server ends within @p limit.
bool ends(const Pipe& alive, std::chrono::milliseconds limit) {
    pollfd p{alive.read_end, POLLIN, 0};
    return poll(&p, 1, static_cast<int>(limit.count())) == 1;
}

/// Until the server is blocked on a full output pipe.
void wait_until_full(const Pipe& out) {
    int before = -1;
    for (int i = 0; i < 100; ++i) {
        int now = 0;
        ioctl(out.read_end, FIONREAD, &now);
        if (now == before && now > 4096)
            return;
        before = now;
        std::this_thread::sleep_for(300ms);
    }
}

/// Empty, or what went wrong.
std::string run(const char* server, const Case& c) {
    // Before the pipes: it would hold them open.
    pid_t other = 0;
    if (c.other_process && (other = fork()) == 0)
        for (;;)
            pause();
    const Pipe in, out, alive, ready;
    const pid_t client = fork();
    if (client == 0)
        run_client(server, c, other, in, out, alive, ready);
    close(alive.write_end);
    close(ready.write_end);
    close(in.read_end);
    close(out.write_end);
    if (!c.hold_input)
        close(in.write_end);
    const auto end = [](pid_t process) {
        kill(process, SIGKILL);
        waitpid(process, nullptr, 0);
    };
    std::string wrong;
    pid_t started = 0;
    if (read(ready.read_end, &started, sizeof started) != sizeof started) {
        wrong = "the server did not answer `initialize`";
    }
    if (c.other_process) {
        end(other);
        if (wrong.empty() && ends(alive, 4s))
            wrong = "the server ended with a process that is not its client";
    }
    if (wrong.empty() && c.ask_much)
        wait_until_full(out);
    if (!c.hold_output)
        close(out.read_end);
    if (c.unreaped)
        kill(client, SIGKILL);
    else
        end(client);
    if (!ends(alive, 45s)) {
        if (wrong.empty())
            wrong = "the server outlived its client";
        if (started > 0)
            kill(started, SIGKILL);
    }
    if (c.unreaped)
        waitpid(client, nullptr, 0);
    return wrong;
}

} // namespace

int main(int argc, char* argv[]) {
    if (argc != 2) {
        std::cerr << "usage: client_death_smoke <lazyverilog-lsp>\n";
        return 2;
    }
    const std::vector<Case> cases = {
        {.name = "killed"},
        {.name = "killed, its input pipe held", .hold_input = true},
        {.name = "killed and not reaped, its input pipe held", .hold_input = true, .unreaped = true},
        {.name = "killed, its output pipe held and full", .hold_output = true, .ask_much = true},
        {.name = "`processId` is not the client's", .other_process = true},
    };
    // Each in a process of its own, so no case holds another one's pipes.
    std::vector<pid_t> runs;
    for (const Case& c : cases) {
        const pid_t process = fork();
        if (process == 0) {
            const std::string wrong = run(argv[1], c);
            if (!wrong.empty())
                std::cerr << "FAIL: " + c.name + ": " + wrong + "\n";
            _exit(wrong.empty() ? 0 : 1);
        }
        runs.push_back(process);
    }
    int failed = 0;
    for (const pid_t process : runs) {
        int status = 0;
        waitpid(process, &status, 0);
        failed += status != 0;
    }
    std::cout << cases.size() - failed << " of " << cases.size() << " cases passed\n";
    return failed != 0;
}
