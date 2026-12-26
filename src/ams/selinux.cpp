// SPDX-License-Identifier: GPL-3.0-or-later
#include "ams/selinux.hpp"

#include "config.hpp"
#include "fs.hpp"
#include "logger.hpp"

#include <cerrno>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace apm::ams {
namespace {

// Both daemons rebuild overlays. A per-install, boot-specific receipt keeps
// apmd and partition retries from activating a module before amsd loads it.
constexpr char kReceipt[] = ".ams-policy-boot";

std::string bootId() {
  std::string id;
  if (!fs::readFile("/proc/sys/kernel/random/boot_id", id))
    return {};
  return id;
}

bool trusted(const std::string &path, mode_t kind) {
  struct stat st{};
  return ::lstat(path.c_str(), &st) == 0 && (st.st_mode & S_IFMT) == kind &&
         st.st_uid == 0 && !(st.st_mode & S_IWOTH) &&
         (!(st.st_mode & S_IWGRP) || st.st_gid == 0);
}

// libselinux is a platform library, outside the NDK. Resolve its stable file
// labeling API lazily so other modules still work when it is unavailable.
struct SelinuxApi {
  struct Option {
    int type;
    const char *value;
  };
  void *lib = ::dlopen("libselinux.so", RTLD_NOW | RTLD_LOCAL);
  template <typename T> T symbol(const char *name) {
    return lib ? reinterpret_cast<T>(::dlsym(lib, name)) : nullptr;
  }
  using Open = selabel_handle *(*)(unsigned, const Option *, unsigned);
  using Lookup = int (*)(selabel_handle *, char **, const char *, int);
  Open open = symbol<Open>("selabel_open");
  Lookup lookup = symbol<Lookup>("selabel_lookup");
  void (*close)(selabel_handle *) =
      symbol<void (*)(selabel_handle *)>("selabel_close");
  void (*freecon)(char *) = symbol<void (*)(char *)>("freecon");
};

const SelinuxApi &api() {
  static const SelinuxApi instance;
  return instance;
}

} // namespace

bool hasModulePolicy(const std::string &dir) {
  if (config::isEmulatorMode())
    return false;
  struct stat st{};
  return ::lstat(fs::joinPath(dir, "selinux").c_str(), &st) == 0 ||
         errno != ENOENT;
}

bool readModulePolicy(const std::string &dir, ModulePolicy &policy,
                      std::string &error) {
  policy = {};
  const auto root = fs::joinPath(dir, "selinux");
  const auto modules = config::getModulesDir();
  if (!trusted(modules.substr(0, modules.rfind('/')), S_IFDIR) ||
      !trusted(modules, S_IFDIR) || !trusted(dir, S_IFDIR) ||
      !trusted(root, S_IFDIR) ||
      !trusted(fs::joinPath(dir, "module-info.json"), S_IFREG) ||
      !trusted(fs::joinPath(dir, "state.json"), S_IFREG)) {
    error = "Unsafe SELinux module directory or metadata in " + dir;
    return false;
  }
  for (const auto &name : fs::listDir(root)) {
    const auto path = fs::joinPath(root, name);
    const bool cil =
        name.size() > 4 && name.compare(name.size() - 4, 4, ".cil") == 0;
    if (!cil && name != "file_contexts")
      continue;
    if (!trusted(path, S_IFREG)) {
      error = "Unsafe SELinux input " + path;
      return false;
    }
    if (cil)
      policy.cil.push_back(path);
    else
      policy.fileContexts = path;
  }
  if (policy.cil.empty() && policy.fileContexts.empty()) {
    error = "No *.cil or file_contexts in " + root;
    return false;
  }
  return true;
}

bool policyReady(const std::string &dir) {
  if (!hasModulePolicy(dir))
    return true;
  const auto path = fs::joinPath(dir, kReceipt);
  std::string id;
  return trusted(path, S_IFREG) && fs::readFile(path, id) && !id.empty() &&
         id == bootId();
}

bool clearPolicyReady(const std::string &dir) {
  return fs::removeFile(fs::joinPath(dir, kReceipt));
}

bool markPolicyReady(const std::string &dir) {
  const auto id = bootId();
  if (id.empty())
    return false;
  int fd = ::open(fs::joinPath(dir, kReceipt).c_str(),
                  O_WRONLY | O_CLOEXEC | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
  if (fd < 0)
    return false;
  const auto n = ::write(fd, id.data(), id.size());
  return ::close(fd) == 0 && n == static_cast<ssize_t>(id.size());
}

FileContexts openFileContexts(const std::string &path) {
  const auto &se = api();
  if (!se.open || !se.close || !se.lookup || !se.freecon) {
    logger::error("AMS: libselinux file context API unavailable");
    return {};
  }
  // Use the fd path to prevent auto-loading sibling .bin or .subs files.
  int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0)
    return {};
  const auto procPath = "/proc/self/fd/" + std::to_string(fd);
  constexpr int kFile = 0, kBaseOnly = 2, kPath = 3;
  const SelinuxApi::Option options[] = {{kPath, procPath.c_str()},
                                        {kBaseOnly, "1"}};
  auto *handle = se.open(kFile, options, 2);
  ::close(fd);
  return handle ? FileContexts(handle, se.close) : FileContexts{};
}

bool lookupFileContext(const FileContexts &contexts, const std::string &path,
                       mode_t mode, std::string &label) {
  label.clear();
  char *value = nullptr;
  if (!contexts)
    return true;
  if (api().lookup(contexts.get(), &value, path.c_str(), mode) != 0)
    return errno == ENOENT;
  label = value;
  api().freecon(value);
  return true;
}

} // namespace apm::ams
