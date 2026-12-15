#include "recovery_feedback.h"

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <list>
#include <mutex>
#include <signal.h>
#include <spawn.h>
#include <string>
#include <system_error>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern char** environ;

// Linux hosts give a plug-in no toolkit of its own, so the panel is the
// desktop's zenity progress dialog, run as a separate process. It keeps
// drawing and takes Cancel even while the host's UI thread runs the work.
// Without zenity (or a display) there is no panel and the inspector status
// still reports progress, as before.
namespace recovery_feedback {
namespace {
struct Panel {
 std::shared_ptr<State> state;
 pid_t child = -1;
 int input = -1;
 std::thread thread;
 std::atomic<bool> stop{false}, exited{false};
};

std::mutex panelsMutex;
std::list<Panel> panels;

bool busy(int phase) { return phase == State::Queued || phase == State::Running; }

std::string findZenity() {
 const char* path = std::getenv("PATH");
 std::string dirs = path && *path ? path : "";
 dirs += ":/usr/bin:/usr/local/bin:/bin";
 for (size_t start = 0; start <= dirs.size();) {
  const size_t end = dirs.find(':', start);
  const std::string dir = dirs.substr(start, end == std::string::npos ? std::string::npos : end - start);
  if (!dir.empty()) {
   const std::string candidate = dir + "/zenity";
   if (access(candidate.c_str(), X_OK) == 0) return candidate;
  }
  if (end == std::string::npos) break;
  start = end + 1;
 }
 return {};
}

void writeAll(int fd, const std::string& text) {
 const char* data = text.data();
 size_t left = text.size();
 while (left) {
  const ssize_t written = ::write(fd, data, left);
  if (written < 0) {
   if (errno == EINTR) continue;
   return;  // the dialog has gone; the loop notices the exit
  }
  data += written;
  left -= size_t(written);
 }
}

// The host's library path (Resolve: /opt/resolve/libs) would make the
// dialog load the host's own copies of system libraries.
std::vector<char*> childEnvironment(std::vector<std::string>& storage) {
 for (char** entry = environ; entry && *entry; ++entry) {
  if (!std::strncmp(*entry, "LD_LIBRARY_PATH=", 16) || !std::strncmp(*entry, "LD_PRELOAD=", 11)) continue;
  storage.emplace_back(*entry);
 }
 std::vector<char*> out;
 for (auto& value : storage) out.push_back(value.data());
 out.push_back(nullptr);
 return out;
}

bool spawn(Panel& panel, const std::string& zenity) {
 int fds[2];
 if (pipe2(fds, O_CLOEXEC) != 0) return false;
 std::vector<std::string> args = {zenity, "--progress", "--auto-close", "--width=480",
  "--title=" + panel.state->title, "--text=" + statusText(*panel.state), "--percentage=0"};
 std::vector<char*> argv;
 for (auto& arg : args) argv.push_back(arg.data());
 argv.push_back(nullptr);
 std::vector<std::string> storage;
 auto env = childEnvironment(storage);
 posix_spawn_file_actions_t actions;
 posix_spawn_file_actions_init(&actions);
 posix_spawn_file_actions_adddup2(&actions, fds[0], STDIN_FILENO);
 posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
 posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
 pid_t child = -1;
 const int error = posix_spawn(&child, zenity.c_str(), &actions, nullptr, argv.data(), env.data());
 posix_spawn_file_actions_destroy(&actions);
 close(fds[0]);
 if (error) {
  close(fds[1]);
  return false;
 }
 panel.child = child;
 panel.input = fds[1];
 return true;
}

void run(Panel& panel) {
 // Writing to a dialog the user closed must not raise SIGPIPE in the host.
 sigset_t pipeSignal;
 sigemptyset(&pipeSignal);
 sigaddset(&pipeSignal, SIGPIPE);
 pthread_sigmask(SIG_BLOCK, &pipeSignal, nullptr);

 auto& state = *panel.state;
 const auto opened = std::chrono::steady_clock::now();
 std::string lastText;
 int lastPercent = -1;
 bool childGone = false;
 for (;;) {
  int status = 0;
  if (waitpid(panel.child, &status, WNOHANG) == panel.child) {
   childGone = true;
   // Cancel or the window's close button: the first stops the work.
   if (busy(state.phase.load()) && !panel.stop.load()) requestCancel(state);
   break;
  }
  const int phase = state.phase.load();
  const int total = state.total.load(), done = state.done.load();
  const double elapsed = busy(phase)
   ? std::chrono::duration<double>(std::chrono::steady_clock::now() - opened).count()
   : state.seconds.load();
  char details[96];
  std::snprintf(details, sizeof details, "  Elapsed: %.0f s%s", elapsed,
                busy(phase) && state.cancel.load() ? " (stopping at a safe boundary)" : "");
  std::string text = statusText(state) + details;
  if (const char* hint = queuedHint(state, elapsed)) text += std::string("  ") + hint;
  if (text != lastText) writeAll(panel.input, "# " + text + "\n");
  lastText = text;
  // 100 closes the dialog; only a completed run may reach it.
  int percent = total > 0 ? int(100LL * std::min(std::max(done, 0), total) / total) : 0;
  if (busy(phase)) percent = std::min(percent, 99);
  else if (phase == State::Complete) percent = 100;
  if (percent != lastPercent) writeAll(panel.input, std::to_string(percent) + "\n");
  lastPercent = percent;
  if (!busy(phase) || panel.stop.load()) {
   // Leave a cancelled or failed result on screen for a moment.
   if (phase != State::Complete && !panel.stop.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1500));
   break;
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
 }
 close(panel.input);
 panel.input = -1;
 if (!childGone) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  int status = 0;
  for (;;) {
   if (waitpid(panel.child, &status, WNOHANG) == panel.child) break;
   if (std::chrono::steady_clock::now() > end) {
    kill(panel.child, SIGTERM);
    waitpid(panel.child, &status, 0);
    break;
   }
   std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
 }
 const timespec now{0, 0};
 while (sigtimedwait(&pipeSignal, nullptr, &now) == SIGPIPE) {}
 state.presented = false;
}
}

void show(const std::shared_ptr<State>& state) {
 if (!std::getenv("DISPLAY") && !std::getenv("WAYLAND_DISPLAY")) return;
 static const std::string zenity = findZenity();
 if (zenity.empty()) return;
 std::lock_guard<std::mutex> lock(panelsMutex);
 for (auto it = panels.begin(); it != panels.end();) {
  if (it->exited.load()) {
   it->thread.join();
   it = panels.erase(it);
  } else {
   if (!busy(it->state->phase.load())) it->stop = true;
   ++it;
  }
 }
 panels.emplace_back();
 auto& panel = panels.back();
 panel.state = state;
 if (!spawn(panel, zenity)) {
  panels.pop_back();
  return;
 }
 state->presented = true;
 try {
  panel.thread = std::thread([&panel] {
   run(panel);
   panel.exited = true;
  });
 } catch (const std::system_error&) {
  close(panel.input);
  kill(panel.child, SIGTERM);
  waitpid(panel.child, nullptr, 0);
  state->presented = false;
  panels.pop_back();
 }
}

void shutdown() {
 std::lock_guard<std::mutex> lock(panelsMutex);
 for (auto& panel : panels) panel.stop = true;
 for (auto& panel : panels)
  if (panel.thread.joinable()) panel.thread.join();
 panels.clear();
}
}
