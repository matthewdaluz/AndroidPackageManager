// SPDX-License-Identifier: GPL-3.0-or-later
#include "ams/module_manager.hpp"
#include "config.hpp"
#include "fs.hpp"
#include "logger.hpp"

#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace apm::ams {
namespace {

struct TempFile {
  int fd = -1;
  explicit TempFile(const std::string &dir) {
    auto path = fs::joinPath(dir, "secilc-XXXXXX");
    fd = ::mkstemp(path.data());
    if (fd >= 0)
      ::unlink(path.c_str());
  }
  ~TempFile() {
    if (fd >= 0)
      ::close(fd);
  }
};

bool readVersion(const std::string &path, std::string &version) {
  if (!fs::readFile(path, version))
    return false;
  version.erase(version.find_last_not_of("\r\n ") + 1);
  return !version.empty() && version.size() <= 16 &&
         version.find_first_not_of("0123456789.") == std::string::npos &&
         version.find('.') == version.rfind('.') && version.front() != '.' &&
         version.back() != '.';
}

// Follow init's split-policy input order. Selecting the vendor's mapping
// version matters on devices whose system and vendor images differ.
bool compilerArgs(std::vector<std::string> &args, std::string &error) {
  const std::string system = "/system/etc/selinux/";
  const std::string vendor = "/vendor/etc/selinux/";
  std::string mapping, version;
  if (!readVersion(vendor + "plat_sepolicy_vers.txt", mapping) ||
      !readVersion("/sys/fs/selinux/policyvers", version)) {
    error = "Cannot determine vendor mapping or kernel SELinux policy version";
    return false;
  }
  args = {"/system/bin/secilc",
          system + "plat_sepolicy.cil",
          "-m",
          "-M",
          "true",
          "-G",
          "-c",
          version,
          system + "mapping/" + mapping + ".cil",
          "-f",
          "/dev/null"};

  auto optional = [&](const std::string &path) {
    if (::access(path.c_str(), F_OK) == 0)
      args.push_back(path);
    else if (errno != ENOENT)
      error = "Cannot check " + path + ": " + std::strerror(errno);
  };
  optional(system + "mapping/" + mapping + ".compat.cil");
  for (const std::string partition : {"system_ext", "product"}) {
    const auto dir = "/" + partition + "/etc/selinux/";
    optional(dir + partition + "_sepolicy.cil");
    optional(dir + "mapping/" + mapping + ".cil");
    if (partition == "system_ext")
      optional(dir + "mapping/" + mapping + ".compat.cil");
  }
  args.push_back(vendor + "plat_pub_versioned.cil");
  args.push_back(vendor + "vendor_sepolicy.cil");
  optional("/odm/etc/selinux/odm_sepolicy.cil");
  const auto genfsPath = vendor + "genfs_labels_version.txt";
  std::string genfs;
  if (readVersion(genfsPath, genfs))
    optional(system + "plat_sepolicy_genfs_" + genfs + ".cil");
  else if (::access(genfsPath.c_str(), F_OK) == 0 || errno != ENOENT)
    error = "Cannot read " + genfsPath;
  return error.empty();
}

bool runCompiler(std::vector<std::string> &args, int diagnostics,
                 std::string &error) {
  std::vector<char *> argv;
  for (auto &arg : args)
    argv.push_back(arg.data());
  argv.push_back(nullptr);

  const pid_t pid = ::fork();
  if (pid < 0) {
    error = std::string("Cannot fork secilc: ") + std::strerror(errno);
    return false;
  }
  if (pid == 0) {
    ::dup2(diagnostics, STDERR_FILENO);
    ::execv(argv[0], argv.data());
    _exit(127);
  }

  using namespace std::chrono_literals;
  const auto deadline = std::chrono::steady_clock::now() + 60s;
  int status;
  for (;;) {
    const pid_t result = ::waitpid(pid, &status, WNOHANG);
    if (result == pid)
      break;
    if (result < 0 && errno != EINTR) {
      error = std::string("Cannot wait for secilc: ") + std::strerror(errno);
      return false;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      ::kill(pid, SIGKILL);
      while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
      }
      error = "secilc timed out";
      return false;
    }
    std::this_thread::sleep_for(50ms);
  }
  if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
    return true;
  error = WIFEXITED(status)
              ? "secilc exited " + std::to_string(WEXITSTATUS(status))
              : "secilc terminated by signal";
  char buf[2048];
  const auto n = ::pread(diagnostics, buf, sizeof(buf), 0);
  if (n > 0)
    error += ": " + std::string(buf, n);
  return false;
}

// Retain the exact compiler output only through the initial overlay pass.
// Never read compiler inputs or run secilc again through module mounts.
struct BootPolicy {
  void *data = MAP_FAILED;
  size_t size = 0;
  BootPolicy() = default;
  BootPolicy(const BootPolicy &) = delete;
  BootPolicy &operator=(const BootPolicy &) = delete;

  ~BootPolicy() {
    if (data != MAP_FAILED)
      ::munmap(data, size);
  }

  bool load(std::string &error) const {
    error.clear();
    int fd = ::open("/sys/fs/selinux/load", O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
      error = std::string("Cannot open SELinux policy loader: ") +
              std::strerror(errno);
      return false;
    }
    // selinuxfs expects the complete binary in a single write.
    const auto written = ::write(fd, data, size);
    if (written < 0)
      error = std::string("Cannot load SELinux policy: ") + std::strerror(errno);
    else if (static_cast<size_t>(written) != size)
      error = "Incomplete SELinux policy write";
    ::close(fd);
    return error.empty();
  }
};

bool compilePolicy(const std::vector<std::string> &fragments, BootPolicy &policy,
                   std::string &error) {
  error.clear();
  std::vector<std::string> args;
  if (!compilerArgs(args, error))
    return false;
  if (::access(args.front().c_str(), X_OK) != 0) {
    error = "Cannot execute " + args.front() + ": " + std::strerror(errno);
    return false;
  }
  const auto runtime = config::getModuleRuntimeDir();
  if (!fs::createDirs(runtime, 0700)) {
    error = "Cannot create " + runtime;
    return false;
  }
  TempFile output(runtime), diagnostics(runtime);
  if (output.fd < 0 || diagnostics.fd < 0) {
    error = "Cannot create private secilc scratch files";
    return false;
  }
  args.push_back("-o");
  args.push_back("/proc/self/fd/" + std::to_string(output.fd));
  args.insert(args.end(), fragments.begin(), fragments.end());
  if (!runCompiler(args, diagnostics.fd, error))
    return false;

  struct stat st{};
  if (::fstat(output.fd, &st) != 0 || st.st_size <= 0 ||
      st.st_size > 64 * 1024 * 1024) {
    error = "Invalid compiled SELinux policy size";
    return false;
  }
  policy.size = static_cast<size_t>(st.st_size);
  policy.data =
      ::mmap(nullptr, policy.size, PROT_READ, MAP_PRIVATE, output.fd, 0);
  if (policy.data == MAP_FAILED) {
    error = std::string("Cannot map compiled policy: ") + std::strerror(errno);
    return false;
  }
  return true;
}

// Only the Binder service tables in AMS mount targets affect this cache.
using ServiceTables = std::map<std::string, std::string>;
ServiceTables serviceTables() {
  ServiceTables files;
  for (const auto *path : {"/system/etc/selinux/plat_service_contexts",
                           "/vendor/etc/selinux/vendor_service_contexts",
                           "/product/etc/selinux/product_service_contexts"}) {
    struct stat st{};
    std::string contents;
    if (::lstat(path, &st) == 0 && S_ISREG(st.st_mode) &&
        fs::readFile(path, contents))
      files.emplace(path, std::move(contents));
  }
  return files;
}

} // namespace

bool ModuleManager::applyBootModules(std::string *errorMsg) {
  if (config::isEmulatorMode())
    return applyEnabledModules(errorMsg);
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  std::vector<std::string> fragments, modules;
  for (const auto &name : fs::listDir(modulesRoot_)) {
    const auto dir = modulePath(name);
    ModuleInfo info;
    ModuleState state;
    if (!hasModulePolicy(dir) || !loadModule(name, info, state, nullptr) ||
        !state.enabled || info.name != name)
      continue;
    ModulePolicy policy;
    std::string error;
    if (!readModulePolicy(dir, policy, error)) {
      logger::error("AMS: " + error);
      continue;
    }
    if (!clearPolicyReady(dir)) {
      logModuleEvent(name, "Cannot reset SELinux boot state");
      continue;
    }
    if (!policy.fileContexts.empty() &&
        !openFileContexts(policy.fileContexts)) {
      logModuleEvent(name, "Failed to read SELinux file_contexts");
      continue;
    }
    if (policy.cil.empty()) {
      if (!markPolicyReady(dir))
        logModuleEvent(name, "Failed to record SELinux context readiness");
      continue;
    }
    modules.push_back(name);
    fragments.insert(fragments.end(), policy.cil.begin(), policy.cil.end());
  }

  // One compilation allows cross-fragment references and prevents a later
  // module from replacing the policy loaded for an earlier one.
  if (fragments.empty())
    return applyEnabledModules(errorMsg);

  // App and policy-free modules must be visible before a slow, unrelated
  // policy compilation can delay Android's PackageManager system scan.
  const auto serviceTablesBefore = serviceTables();
  std::string earlyError;
  if (!applyEnabledModules(&earlyError)) {
    logger::warn("AMS: early overlay pass failed: " + earlyError);
  }

  std::string error;
  BootPolicy binary;
  if (!compilePolicy(fragments, binary, error) || !binary.load(error)) {
    logger::error("AMS: " + error);
    for (const auto &name : modules)
      logModuleEvent(name,
                     "SELinux policy load failed, skipping module: " + error);
    return applyEnabledModules(errorMsg);
  }
  for (const auto &name : modules) {
    if (markPolicyReady(modulePath(name)))
      logModuleEvent(name, "Loaded SELinux policy");
    else
      logModuleEvent(name, "Failed to record SELinux policy readiness");
  }

  // servicemanager may already have cached the old service names in response
  // to the first policy load. Signal the change once the new tables are visible,
  // before any module starts services. Keep unrelated boots single-load.
  if (!applyEnabledModules(errorMsg))
    return false;
  if (serviceTablesBefore != serviceTables()) {
    if (!binary.load(error)) {
      if (errorMsg)
        *errorMsg = "Cannot refresh Binder service contexts: " + error;
      return false;
    }
    logger::info("AMS: refreshed Binder service contexts after mounting overlays");
  }
  return true;
}

} // namespace apm::ams
