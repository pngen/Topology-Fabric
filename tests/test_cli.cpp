// Runs the topology-fabric program: exit codes, argument checking, JSON.
#include "test_harness.hpp"
#include "topology_fabric/json.hpp"
#include <string>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/wait.h>
#endif

namespace {

struct Run { int code = -1; std::string out; };

// Starts the program with UTF-8 arguments and collects everything it prints.
Run run(const std::string& args) {
  Run r;
#ifdef _WIN32
  const std::string line = "\"" TF_CLI_PATH "\" " + args;
  std::wstring wide(line.size() + 1, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, line.c_str(), -1, wide.data(), static_cast<int>(wide.size()));
  SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
  HANDLE rd = nullptr, wr = nullptr;
  if (!CreatePipe(&rd, &wr, &sa, 0)) return r;
  SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdOutput = si.hStdError = wr;
  PROCESS_INFORMATION pi{};
  const BOOL ok = CreateProcessW(nullptr, wide.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
  CloseHandle(wr);
  if (ok) {
    char buf[4096];
    for (DWORD n = 0; ReadFile(rd, buf, sizeof(buf), &n, nullptr) && n > 0;) r.out.append(buf, n);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    r.code = static_cast<int>(code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
  }
  CloseHandle(rd);
#else
  std::FILE* p = popen(("\"" TF_CLI_PATH "\" " + args + " 2>&1").c_str(), "r");
  if (!p) return r;
  char buf[4096];
  for (size_t n; (n = std::fread(buf, 1, sizeof(buf), p)) > 0;) r.out.append(buf, n);
  const int status = pclose(p);
  r.code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
  return r;
}

bool gives(const std::string& args, int code, const std::string& text) {
  const Run r = run(args);
  if (r.code == code && r.out.find(text) != std::string::npos) return true;
  std::fprintf(stderr, "  FAIL '%s' -> exit %d: %.600s\n", args.c_str(), r.code, r.out.c_str());
  return false;
}

}  // namespace

TF_TEST(cli_commands_work) {
  ASSERT(gives("", 0, "Usage:"));
  ASSERT(gives("info", 0, "generation:"));
  ASSERT(gives("nodes", 0, ""));
  ASSERT(gives("edges", 0, ""));
  ASSERT(gives("validate", 0, "valid: yes"));
  ASSERT(gives("stats", 0, "discovery_runs=1"));
  ASSERT(gives("diff", 0, "generation 1 -> "));
  ASSERT(gives("selftest", 0, "selftest: OK"));
}

TF_TEST(cli_unknown_command_fails) {
  ASSERT(gives("dsicover", 2, "unknown command 'dsicover'"));
}

TF_TEST(cli_unknown_argument_fails) {
  ASSERT(gives("info --jsn", 2, "'--jsn'"));
  ASSERT(gives("nodes gpu", 2, "'gpu'"));
  ASSERT(gives("info --from x", 2, "'--from'"));
}

TF_TEST(cli_missing_node_fails) {
  ASSERT(gives("path", 2, "--from"));
  ASSERT(gives("path --from --to x", 2, "--from needs a value"));
  ASSERT(gives("distance --from no-such-node --to no-such-node", 1, "no-such-node"));
  ASSERT(gives("explain", 2, "--from"));
  ASSERT(gives("rank", 2, "--source"));
}

TF_TEST(cli_bad_value_fails) {
  ASSERT(gives("rank --source x --type gpu", 2, "'gpu' is no node type"));
  ASSERT(gives("rank --source x --max 12abc", 2, "'12abc' is no whole number"));
  ASSERT(gives("rank --source x --max -1", 2, "'-1' is no whole number"));
}

#ifdef _WIN32
TF_TEST(cli_ambiguous_name_fails) {
  ASSERT(gives("path --from CPU --to CPU", 1, "use the id of one"));
}
#endif

#ifdef _MSC_VER  // other compilers do not embed the manifest
TF_TEST(cli_names_are_utf8) {
  const std::string name = "w\xC3\xB6rk-\xE4\xBF\x9D\xE5\xAD\x98";
  ASSERT(gives("path --from " + name + " --to x", 1, name));
}
#endif

TF_TEST(cli_json_is_json) {
  for (const std::string args : {"selftest", "measure", "benchmark", "discover", "nodes", "edges", "validate", "stats", "diff"}) {
    const Run r = run(args + " --json");
    ASSERT(r.code == 0);
    const bool ok = topology_fabric::json::parse(r.out).ok();
    if (!ok) std::fprintf(stderr, "  FAIL '%s --json' printed: %.200s\n", args.c_str(), r.out.c_str());
    ASSERT(ok);
  }
}

#ifdef _WIN32
TF_TEST(cli_path_commands_print_json) {
  for (const std::string command : {"path", "distance", "explain"}) {
    const Run r = run(command + " --from \"CPU 0\" --to \"NUMA 0\" --json");
    ASSERT(r.code == 0);
    ASSERT(topology_fabric::json::parse(r.out).ok());
  }
}

TF_TEST(cli_rank_without_a_candidate_fails) {
  // No provider contributes a shared memory domain, so there is no path to one.
  ASSERT(gives("rank --source \"CPU 0\" --type numa_node", 0, "cost="));
  ASSERT(gives("rank --source \"CPU 0\" --type shared_memory_domain", 1, "no reachable candidate"));
}
#endif
