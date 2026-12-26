/*
 * APM - Android Package Manager
 *
 * Skidworks Open-Engineering - Software Branch
 * Copyright (C) 2027 Skidworks Open-Engineering
 *
 * File: module_manager.cpp
 * Purpose: Implement AMS module lifecycle management plus OverlayFS
 * orchestration.
 * Last Modified: November 15th, 2026. - 09:14 AM EST.
 * Author: Matthew DaLuz - Skidworks Founder
 *
 * APM is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * APM is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with APM. If not, see <https://www.gnu.org/licenses/>.
 *
 */

#include "ams/module_manager.hpp"

#include "ams/module_info.hpp"
#include "config.hpp"
#include "fs.hpp"
#include "logger.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <future>
#include <limits.h>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

using apm::ams::OverlayLayer;

constexpr const char *kLogFileTag = "module_manager.cpp";
std::atomic<bool> gSelinuxMountContextDisabled{false};

struct ScopedTempDir {
  explicit ScopedTempDir(std::string p) : path(std::move(p)) {}
  ~ScopedTempDir() {
    if (!path.empty()) {
      apm::fs::removeDirRecursive(path);
    }
  }
  void release() { path.clear(); }
  std::string path;
};

struct OverlayTarget {
  const char *name;
  const char *mountPoint;
};

constexpr OverlayTarget kOverlayTargets[] = {
    {"system", "/system"},
    {"vendor", "/vendor"},
    {"product", "/product"},
};

std::string baseMirrorPath(const OverlayTarget &target) {
  return apm::fs::joinPath(apm::config::getModuleRuntimeBaseDir(),
                           target.name);
}

std::string baseMirrorSourcePath(const OverlayTarget &target) {
  return apm::fs::joinPath(apm::config::getModuleRuntimeDir(),
                           std::string("base-source-") + target.name);
}

std::string normalizeMountPath(const std::string &p) {
  if (p.size() > 1 && p.back() == '/')
    return p.substr(0, p.size() - 1);
  return p;
}

std::string resolveForMount(const std::string &path) {
  char resolvedBuf[PATH_MAX];
  if (::realpath(path.c_str(), resolvedBuf)) {
    return normalizeMountPath(resolvedBuf);
  }
  return normalizeMountPath(path);
}

bool isRegularFile(const std::string &path) { return apm::fs::isFile(path); }

bool ensureDir(const std::string &path) { return apm::fs::createDirs(path); }

std::string shellEscapeSingleQuotes(const std::string &value) {
  std::string out;
  out.reserve(value.size() + 8);
  for (char c : value) {
    if (c == '\'') {
      out += "'\\''";
    } else {
      out.push_back(c);
    }
  }
  return out;
}

bool runCommand(const std::string &cmd, std::string *errorMsg) {
  const bool debugEnabled = apm::logger::isDebugEnabled();
  if (debugEnabled) {
    apm::logger::debug(std::string(kLogFileTag) + ": runCommand exec='" + cmd +
                       "'");
  }

  int rc = ::system(cmd.c_str());
  if (debugEnabled) {
    apm::logger::debug(std::string(kLogFileTag) +
                       ": runCommand result rc=" + std::to_string(rc));
  }

  if (rc != 0) {
    if (errorMsg)
      *errorMsg =
          "Command failed: " + cmd + " (exit code " + std::to_string(rc) + ")";
    return false;
  }
  return true;
}

bool unmountPath(const std::string &path, std::string *errorMsg) {
  if (::umount2(path.c_str(), MNT_DETACH) == 0)
    return true;

  int err = errno;
  if (err == EINVAL || err == ENOENT)
    return true;

  if (errorMsg)
    *errorMsg = "Failed to unmount " + path + ": " + std::strerror(err);
  return false;
}

bool shouldTrySelinuxMountContext() {
  return !gSelinuxMountContextDisabled.load(std::memory_order_relaxed);
}

void disableSelinuxMountContextForBoot(const std::string &mountPoint,
                                       const std::string &mountKind,
                                       int err) {
  if (err != EACCES && err != EPERM)
    return;

  bool expected = false;
  if (gSelinuxMountContextDisabled.compare_exchange_strong(
          expected, true, std::memory_order_relaxed,
          std::memory_order_relaxed)) {
    apm::logger::warn(
        "AMS overlay: SELinux denied " + mountKind + " context mount at " +
        mountPoint + "; disabling context= mount attempts for this boot");
  }
}

bool readMountType(const std::string &path, std::string &type) {
  std::ifstream mounts("/proc/self/mounts");
  if (!mounts.is_open())
    return false;

  std::string resolved = resolveForMount(path);

  auto isWithinMount = [](const std::string &p,
                          const std::string &mountPoint) {
    if (mountPoint == "/")
      return true;
    if (p.size() < mountPoint.size())
      return false;
    if (p.compare(0, mountPoint.size(), mountPoint) != 0)
      return false;
    return p.size() == mountPoint.size() || p[mountPoint.size()] == '/';
  };

  std::string bestType;
  size_t bestMatchLen = 0;
  std::string line;
  while (std::getline(mounts, line)) {
    std::istringstream iss(line);
    std::string source;
    std::string target;
    std::string fsType;
    if (!(iss >> source >> target >> fsType))
      continue;
    target = resolveForMount(target);
    if (!isWithinMount(resolved, target))
      continue;
    if (target.size() > bestMatchLen) {
      bestMatchLen = target.size();
      bestType = fsType;
    }
  }
  if (bestMatchLen == 0)
    return false;

  type = bestType;
  return true;
}

std::vector<std::string> mountCandidatesForTarget(const OverlayTarget &target) {
  std::vector<std::string> out;
  auto addCandidate = [&](const std::string &candidate) {
    if (candidate.empty() || !apm::fs::isDirectory(candidate))
      return;
    std::string fsType;
    if (!readMountType(candidate, fsType))
      return;
    std::string resolved = resolveForMount(candidate);
    if (resolved.empty())
      return;
    if (std::find(out.begin(), out.end(), resolved) == out.end())
      out.push_back(resolved);
  };

  if (std::strcmp(target.name, "system") == 0) {
    // Ordered SAR/system-as-root candidates (AOSP-like preference).
    addCandidate("/system_root/system");
    addCandidate("/system");
    addCandidate("/");
  } else {
    addCandidate(target.mountPoint);
  }

  if (out.empty()) {
    out.push_back(resolveForMount(target.mountPoint));
  }
  return out;
}

std::string effectiveMountPoint(const OverlayTarget &target) {
  auto candidates = mountCandidatesForTarget(target);
  if (!candidates.empty())
    return candidates.front();
  return resolveForMount(target.mountPoint);
}

bool isPathMounted(const std::string &path) {
  std::ifstream mounts("/proc/self/mounts");
  if (!mounts.is_open())
    return false;

  std::string resolved = resolveForMount(path);
  std::string line;
  while (std::getline(mounts, line)) {
    std::istringstream iss(line);
    std::string source;
    std::string target;
    std::string fsType;
    if (!(iss >> source >> target >> fsType))
      continue;
    if (resolveForMount(target) == resolved)
      return true;
  }
  return false;
}

bool isOverlayCandidateReady(const OverlayTarget &target,
                             const std::string &mountPoint) {
  if (std::strcmp(target.name, "system") == 0) {
    std::string fsType;
    return readMountType(mountPoint, fsType);
  }
  return isPathMounted(mountPoint);
}

bool isOverlayMounted(const OverlayTarget &target) {
  std::string type;
  if (!readMountType(effectiveMountPoint(target), type))
    return false;
  return type == "overlay";
}

bool ensureBaseMirrorForTarget(const OverlayTarget &target,
                               const std::string &mountPoint,
                               std::string *errorMsg) {
  std::string baseDir = baseMirrorPath(target);
  std::string sourcePath = baseMirrorSourcePath(target);
  if (!ensureDir(baseDir)) {
    if (errorMsg)
      *errorMsg = "Failed to create base mirror directory for " +
                  std::string(target.name);
    return false;
  }

  if (isPathMounted(baseDir)) {
    std::string previous;
    apm::fs::readFile(sourcePath, previous);
    while (!previous.empty() &&
           (previous.back() == '\n' || previous.back() == '\r' ||
            previous.back() == ' ' || previous.back() == '\t')) {
      previous.pop_back();
    }
    previous = normalizeMountPath(previous);
    if (previous == mountPoint)
      return true;
    std::string unmountErr;
    if (!unmountPath(baseDir, &unmountErr)) {
      if (errorMsg)
        *errorMsg =
            "Failed to refresh base mirror for " + mountPoint + ": " + unmountErr;
      return false;
    }
  }

  std::string currentType;
  if (!readMountType(mountPoint, currentType)) {
    if (errorMsg)
      *errorMsg = "Unable to determine mount type for " +
                  mountPoint;
    return false;
  }

  if (currentType == "overlay") {
    if (errorMsg)
      *errorMsg = std::string("Cannot snapshot base for ") + mountPoint +
          " because it is already overlay-mounted. Reboot into a clean state "
          "before enabling AMS modules.";
    return false;
  }

  if (::mount(mountPoint.c_str(), baseDir.c_str(), nullptr,
              MS_BIND | MS_REC, nullptr) != 0) {
    if (errorMsg)
      *errorMsg = "Failed to mirror " + mountPoint + ": " + std::strerror(errno);
    return false;
  }

  if (::mount(nullptr, baseDir.c_str(), nullptr,
              MS_REMOUNT | MS_BIND | MS_RDONLY, nullptr) != 0) {
    apm::logger::warn("Failed to remount base mirror " + baseDir +
                      " read-only: " + std::strerror(errno));
  }

  apm::fs::writeFile(sourcePath, mountPoint, true);
  ::chmod(sourcePath.c_str(), 0644);
  apm::logger::info("AMS captured base mount for " + mountPoint);
  return true;
}

bool mountBaseOnly(const OverlayTarget &target, const std::string &mountPoint,
                   std::string *errorMsg) {
  if (mountPoint == "/") {
    apm::logger::warn(
        "AMS overlay: skipping base restore bind on '/' for safety");
    if (errorMsg)
      errorMsg->clear();
    return true;
  }
  std::string baseDir = baseMirrorPath(target);
  if (!isPathMounted(baseDir)) {
    if (errorMsg)
      *errorMsg = "Missing base mirror for " + std::string(target.name);
    return false;
  }

  if (::mount(baseDir.c_str(), mountPoint.c_str(), nullptr,
              MS_BIND | MS_REC, nullptr) != 0) {
    if (errorMsg)
      *errorMsg = "Failed to restore base mount for " +
                  mountPoint + ": " + std::strerror(errno);
    return false;
  }

  if (::mount(nullptr, mountPoint.c_str(), nullptr,
              MS_REMOUNT | MS_BIND | MS_RDONLY, nullptr) != 0) {
    apm::logger::warn("Failed to remount " + mountPoint +
                      " read-only after restoring base: " +
                      std::strerror(errno));
  }

  apm::logger::info("AMS restored stock " + mountPoint + " mount");
  return true;
}

bool resetOverlayScratchDir(const std::string &path, std::string *errorMsg) {
  if (!apm::fs::removeDirRecursive(path)) {
    if (errorMsg)
      *errorMsg = "Failed to clear overlay scratch dir: " + path;
    return false;
  }

  if (!ensureDir(path)) {
    if (errorMsg)
      *errorMsg = "Failed to recreate overlay scratch dir: " + path;
    return false;
  }

  return true;
}

bool kernelParamEnabled(const std::string &name) {
  std::string path = "/sys/module/overlay/parameters/" + name;
  std::string value;
  if (!apm::fs::readFile(path, value))
    return false;
  for (char c : value) {
    if (c == 'Y' || c == 'y' || c == '1' || c == 'T' || c == 't')
      return true;
  }
  return false;
}

std::vector<std::string> buildOverlayOptionSuffixes(bool readOnly) {
  std::vector<std::string> suffixes = {
      "",
      ",override_creds=off",
      ",index=off",
      ",index=off,override_creds=off",
      ",index=off,xino=off",
      ",redirect_dir=off,index=off",
      ",redirect_dir=off,index=off,xino=off",
      ",redirect_dir=off,index=off,xino=off,metacopy=off"};

  if (readOnly) {
    suffixes.push_back(",redirect_dir=off");
    suffixes.push_back(",metacopy=off");
  }

  if (kernelParamEnabled("userxattr")) {
    const size_t existing = suffixes.size();
    for (size_t i = 0; i < existing; ++i) {
      suffixes.push_back(suffixes[i] + ",userxattr");
    }
  }

  return suffixes;
}

bool mountOverlayReadOnlyCompat(const std::string &mountPoint,
                                const std::string &lowerDir,
                                const std::string &mountContext,
                                std::string *errorMsg) {
  const std::array<unsigned long, 2> mountFlags = {MS_RDONLY, 0};
  const auto suffixes = buildOverlayOptionSuffixes(true);
  std::string firstErr;
  for (unsigned long flags : mountFlags) {
    for (const auto &suffix : suffixes) {
      if (!mountContext.empty() && shouldTrySelinuxMountContext()) {
        std::ostringstream optsWithContext;
        optsWithContext << "lowerdir=" << lowerDir << suffix
                        << ",context=" << mountContext;
        if (::mount("overlay", mountPoint.c_str(), "overlay", flags,
                    optsWithContext.str().c_str()) == 0) {
          apm::logger::debug(
              "AMS overlay: mounted " + mountPoint +
              " in read-only mode with flags=" + std::to_string(flags) +
              " opts: " + optsWithContext.str());
          if (errorMsg)
            errorMsg->clear();
          return true;
        }

        const int err = errno;
        disableSelinuxMountContextForBoot(mountPoint, "overlay", err);

        std::string attemptErr = std::strerror(err);
        if (firstErr.empty()) {
          firstErr = std::string("Read-only overlay mount failed for ") +
                     mountPoint + ": " + attemptErr;
        }

        apm::logger::warn("AMS overlay: read-only mount attempt failed for " +
                          mountPoint + " with flags=" +
                          std::to_string(flags) + " opts '" +
                          optsWithContext.str() + "': " + attemptErr);
      }

      std::ostringstream opts;
      opts << "lowerdir=" << lowerDir << suffix;
      if (::mount("overlay", mountPoint.c_str(), "overlay", flags,
                  opts.str().c_str()) == 0) {
        apm::logger::debug("AMS overlay: mounted " + mountPoint +
                           " in read-only mode with flags=" +
                           std::to_string(flags) + " opts: " + opts.str());
        if (errorMsg)
          errorMsg->clear();
        return true;
      }

      std::string attemptErr = std::strerror(errno);
      if (firstErr.empty()) {
        firstErr = std::string("Read-only overlay mount failed for ") +
                   mountPoint + ": " + attemptErr;
      }

      apm::logger::warn("AMS overlay: read-only mount attempt failed for " +
                        mountPoint + " with flags=" +
                        std::to_string(flags) + " opts '" + opts.str() +
                        "': " + attemptErr);
    }
  }

  if (errorMsg) {
    *errorMsg = firstErr.empty()
                    ? std::string("Read-only overlay mount failed for ") +
                          mountPoint
                    : firstErr;
  }
  return false;
}

bool copyLayerIntoUpper(const std::string &layerPath, const std::string &upperDir,
                        std::string *errorMsg) {
  if (!apm::fs::isDirectory(layerPath)) {
    return true;
  }

  std::ostringstream cmd;
  cmd << "cp -a '" << shellEscapeSingleQuotes(layerPath) << "/.' '"
      << shellEscapeSingleQuotes(upperDir) << "'";
  if (!runCommand(cmd.str(), errorMsg)) {
    if (errorMsg && !errorMsg->empty()) {
      *errorMsg = "Failed to compose module overlay layer " + layerPath +
                  " into upperdir: " + *errorMsg;
    }
    return false;
  }
  return true;
}

bool relabelTreeForTarget(const std::string &path, const std::string &context) {
  if (context.empty() || path.empty())
    return true;
  if (!apm::fs::isDirectory(path) && !apm::fs::isFile(path))
    return true;

  std::ostringstream cmd;
  cmd << "chcon -hR '" << shellEscapeSingleQuotes(context) << "' '"
      << shellEscapeSingleQuotes(path) << "'";

  std::string err;
  if (runCommand(cmd.str(), &err))
    return true;

  apm::logger::warn("AMS overlay: failed to relabel staged path " + path +
                    " to " + context + ": " + err);
  return false;
}

bool pathExistsNoFollow(const std::string &path) {
  struct stat st {};
  return ::lstat(path.c_str(), &st) == 0;
}

bool relabelPathFromReference(const std::string &path,
                              const std::string &referencePath) {
  if (path.empty() || referencePath.empty())
    return false;
  if (!pathExistsNoFollow(path) || !pathExistsNoFollow(referencePath))
    return false;

  std::ostringstream readCmd;
  readCmd << "ls -Zd '" << shellEscapeSingleQuotes(referencePath) << "'";
  FILE *pipe = ::popen(readCmd.str().c_str(), "r");
  if (!pipe) {
    apm::logger::warn("AMS overlay: failed to query SELinux label for " +
                      referencePath + ": " + std::strerror(errno));
    return false;
  }

  std::string line;
  char buf[512];
  while (::fgets(buf, sizeof(buf), pipe)) {
    line.append(buf);
  }
  int closeRc = ::pclose(pipe);
  if (closeRc != 0) {
    apm::logger::warn("AMS overlay: failed to read SELinux label for " +
                      referencePath + " (rc=" + std::to_string(closeRc) + ")");
    return false;
  }

  std::istringstream iss(line);
  std::string context;
  if (!(iss >> context) || context.empty() || context == "?") {
    apm::logger::warn("AMS overlay: could not parse SELinux label for " +
                      referencePath + " from: " + line);
    return false;
  }

  std::ostringstream cmd;
  cmd << "chcon -h '" << shellEscapeSingleQuotes(context) << "' '"
      << shellEscapeSingleQuotes(path) << "'";

  std::string err;
  if (runCommand(cmd.str(), &err))
    return true;

  apm::logger::warn("AMS overlay: failed to align staged label for " + path +
                    " from reference " + referencePath + ": " + err);
  return false;
}

bool alignStagedTreeLabels(const std::string &stagedRoot,
                           const std::string &baseRoot,
                           const OverlayTarget &target,
                           const std::vector<OverlayLayer> &layers,
                           std::string *errorMsg) {
  auto pending = apm::fs::listDir(stagedRoot, true);
  while (!pending.empty()) {
    const auto relative = std::move(pending.back());
    pending.pop_back();
    const auto staged = apm::fs::joinPath(stagedRoot, relative);
    struct stat st{};
    if (::lstat(staged.c_str(), &st) != 0) {
      if (errorMsg)
        *errorMsg = "Cannot inspect staged path " + staged;
      return false;
    }

    // The last layer supplying this entry wins. Match the logical Android
    // path even when the active system mount is /system_root/system.
    std::string label;
    for (auto it = layers.rbegin(); it != layers.rend(); ++it) {
      if (!pathExistsNoFollow(apm::fs::joinPath(it->path, relative)))
        continue;
      if (it->contexts &&
          !apm::ams::lookupFileContext(
              it->contexts, apm::fs::joinPath(target.mountPoint, relative),
              st.st_mode, label)) {
        if (errorMsg)
          *errorMsg = "SELinux context lookup failed for " + relative;
        return false;
      }
      break;
    }
    if (label.empty()) {
      relabelPathFromReference(staged, apm::fs::joinPath(baseRoot, relative));
    } else if (::lsetxattr(staged.c_str(), "security.selinux", label.c_str(),
                           label.size() + 1, 0) != 0) {
      if (errorMsg)
        *errorMsg = "Failed to label " + staged + " as " + label + ": " +
                    std::strerror(errno);
      return false;
    }

    if (S_ISDIR(st.st_mode)) {
      for (const auto &child : apm::fs::listDir(staged, true))
        pending.push_back(apm::fs::joinPath(relative, child));
    }
  }
  return true;
}

std::string selinuxContextForTarget(const OverlayTarget &target) {
  if (std::strcmp(target.name, "system") == 0)
    return "u:object_r:system_file:s0";
  if (std::strcmp(target.name, "vendor") == 0)
    return "u:object_r:vendor_file:s0";
  if (std::strcmp(target.name, "product") == 0)
    return "u:object_r:product_file:s0";
  return {};
}

bool ensureTmpfsOverlayStagingRoot(const std::string &root,
                                   const std::string &selinuxContext,
                                   std::string *errorMsg) {
  if (!ensureDir(root)) {
    if (errorMsg)
      *errorMsg = "Failed to create tmpfs overlay staging root: " + root;
    return false;
  }

  // Always ensure a dedicated tmpfs mount at this exact path so SELinux
  // mount options can take effect. Inherited parent tmpfs mounts are not
  // sufficient for labeled system content.
  if (isPathMounted(root)) {
    std::string unmountErr;
    if (!unmountPath(root, &unmountErr)) {
      if (errorMsg)
        *errorMsg = "Failed to reset tmpfs staging root " + root + ": " +
                    unmountErr;
      return false;
    }
  }

  bool mountSucceeded = false;
  std::string firstErr;
  const unsigned long tmpfsFlags = MS_NOSUID | MS_NODEV;

  if (!selinuxContext.empty() && shouldTrySelinuxMountContext()) {
    const std::string optWithContext = "mode=0755,context=" + selinuxContext;
    if (::mount("tmpfs", root.c_str(), "tmpfs", tmpfsFlags,
                optWithContext.c_str()) == 0) {
      mountSucceeded = true;
    } else {
      const int err = errno;
      disableSelinuxMountContextForBoot(root, "tmpfs", err);
      firstErr = "Failed to mount tmpfs staging root " + root + " with opts '" +
                 optWithContext + "': " + std::strerror(err);
      apm::logger::warn(firstErr);
    }
  }

  if (!mountSucceeded) {
    const std::string opt = "mode=0755";
    if (::mount("tmpfs", root.c_str(), "tmpfs", tmpfsFlags, opt.c_str()) ==
        0) {
      mountSucceeded = true;
    } else if (firstErr.empty()) {
      const int err = errno;
      firstErr = "Failed to mount tmpfs staging root " + root + " with opts '" +
                 opt + "': " + std::strerror(err);
    }
  }

  if (!mountSucceeded) {
    if (errorMsg)
      *errorMsg = firstErr.empty()
                      ? ("Failed to mount tmpfs staging root " + root)
                      : firstErr;
    return false;
  }

  std::string fsType;
  fsType.clear();
  if (!readMountType(root, fsType) || fsType != "tmpfs") {
    if (errorMsg)
      *errorMsg = "Overlay staging root " + root +
                  " is not tmpfs (detected " +
                  (fsType.empty() ? std::string("unknown") : fsType) + ")";
    return false;
  }
  return true;
}

std::string bindMountStatePath(const OverlayTarget &target) {
  return apm::fs::joinPath(apm::config::getModuleRuntimeDir(),
                           std::string("bind-mounts-") + target.name + ".txt");
}

bool saveBindMountState(const OverlayTarget &target,
                        const std::vector<std::string> &mountedTargets,
                        std::string *errorMsg) {
  std::ostringstream out;
  for (const auto &path : mountedTargets) {
    out << path << "\n";
  }

  const std::string statePath = bindMountStatePath(target);
  if (!apm::fs::writeFile(statePath, out.str(), true)) {
    if (errorMsg)
      *errorMsg = "Failed to persist bind mount state at " + statePath;
    return false;
  }
  ::chmod(statePath.c_str(), 0600);
  return true;
}

bool loadBindMountState(const OverlayTarget &target,
                        std::vector<std::string> &mountedTargets) {
  mountedTargets.clear();
  std::string raw;
  if (!apm::fs::readFile(bindMountStatePath(target), raw))
    return true;

  std::istringstream in(raw);
  std::string line;
  while (std::getline(in, line)) {
    while (!line.empty() &&
           (line.back() == '\n' || line.back() == '\r' || line.back() == ' ' ||
            line.back() == '\t')) {
      line.pop_back();
    }
    if (!line.empty())
      mountedTargets.push_back(line);
  }

  std::sort(mountedTargets.begin(), mountedTargets.end());
  mountedTargets.erase(std::unique(mountedTargets.begin(), mountedTargets.end()),
                       mountedTargets.end());
  return true;
}

bool hasTrackedBindMounts(const OverlayTarget &target) {
  std::vector<std::string> mountedTargets;
  if (!loadBindMountState(target, mountedTargets))
    return false;
  return !mountedTargets.empty();
}

bool unmountTrackedBindMounts(const OverlayTarget &target, std::string *errorMsg) {
  std::vector<std::string> mountedTargets;
  if (!loadBindMountState(target, mountedTargets)) {
    if (errorMsg)
      *errorMsg = "Failed to load bind mount state for " + std::string(target.name);
    return false;
  }

  for (auto it = mountedTargets.rbegin(); it != mountedTargets.rend(); ++it) {
    std::string unmountErr;
    if (!unmountPath(*it, &unmountErr)) {
      if (errorMsg)
        *errorMsg = "Failed to unmount tracked bind mount " + *it + ": " +
                    unmountErr;
      return false;
    }
  }

  if (!saveBindMountState(target, {}, errorMsg))
    return false;
  return true;
}

bool bindMountReadOnly(const std::string &source, const std::string &target,
                       std::string *errorMsg) {
  if (::mount(source.c_str(), target.c_str(), nullptr, MS_BIND, nullptr) != 0) {
    if (errorMsg) {
      *errorMsg = "Failed to bind mount " + source + " -> " + target + ": " +
                  std::strerror(errno);
    }
    return false;
  }

  if (::mount(nullptr, target.c_str(), nullptr,
              MS_REMOUNT | MS_BIND | MS_RDONLY, nullptr) != 0) {
    apm::logger::warn("Failed to remount bind target read-only " + target +
                      ": " + std::strerror(errno));
  }
  apm::logger::debug("AMS overlay: bind backend file target " + target +
                     " source=" + source);
  return true;
}

enum class PathNodeKind { Missing, Directory, Regular, Other };

PathNodeKind pathNodeKindNoFollow(const std::string &path) {
  struct stat st {};
  if (::lstat(path.c_str(), &st) != 0)
    return PathNodeKind::Missing;
  if (S_ISDIR(st.st_mode))
    return PathNodeKind::Directory;
  if (S_ISREG(st.st_mode))
    return PathNodeKind::Regular;
  return PathNodeKind::Other;
}

bool mountBindBackendSubdirOverlay(const std::string &mountContext,
                                   const std::string &stagedDir,
                                   const std::string &baseDir,
                                   const std::string &targetDir,
                                   std::vector<std::string> &mountedNow,
                                   std::string *errorMsg) {
  const std::string lowerDir = stagedDir + ":" + baseDir;
  apm::logger::debug("AMS overlay: bind backend overlay target " + targetDir +
                     " lowerdir=" + lowerDir);
  if (!mountOverlayReadOnlyCompat(targetDir, lowerDir, mountContext,
                                  errorMsg)) {
    return false;
  }
  mountedNow.push_back(targetDir);
  return true;
}

bool applyBindBackendRecursively(const std::string &mountContext,
                                 const std::string &stagedDir,
                                 const std::string &baseDir,
                                 const std::string &targetDir,
                                 std::vector<std::string> &mountedNow,
                                 std::string *errorMsg) {
  if (!apm::fs::isDirectory(stagedDir) || !apm::fs::isDirectory(baseDir) ||
      !apm::fs::isDirectory(targetDir)) {
    if (errorMsg) {
      *errorMsg = "Bind backend requires directory triad staged/base/target at " +
                  stagedDir + ", " + baseDir + ", " + targetDir;
    }
    return false;
  }

  const std::vector<std::string> entries = apm::fs::listDir(stagedDir, false);
  if (entries.empty())
    return true;

  bool needOverlayHere = false;
  for (const auto &entry : entries) {
    const std::string stagedEntry = apm::fs::joinPath(stagedDir, entry);
    const std::string baseEntry = apm::fs::joinPath(baseDir, entry);
    const std::string targetEntry = apm::fs::joinPath(targetDir, entry);

    struct stat stagedStat {};
    if (::lstat(stagedEntry.c_str(), &stagedStat) != 0) {
      if (errorMsg) {
        *errorMsg = "Failed to stat staged entry " + stagedEntry + ": " +
                    std::strerror(errno);
      }
      return false;
    }

    const PathNodeKind baseKind = pathNodeKindNoFollow(baseEntry);
    const PathNodeKind targetKind = pathNodeKindNoFollow(targetEntry);

    if (S_ISDIR(stagedStat.st_mode)) {
      if (baseKind != PathNodeKind::Directory ||
          targetKind != PathNodeKind::Directory) {
        needOverlayHere = true;
        break;
      }
      continue;
    }

    if (S_ISREG(stagedStat.st_mode)) {
      if (baseKind != PathNodeKind::Regular ||
          targetKind != PathNodeKind::Regular) {
        needOverlayHere = true;
        break;
      }
      continue;
    }

    // Symlinks/special files need overlay semantics.
    needOverlayHere = true;
    break;
  }

  if (needOverlayHere) {
    return mountBindBackendSubdirOverlay(mountContext, stagedDir, baseDir,
                                         targetDir, mountedNow, errorMsg);
  }

  for (const auto &entry : entries) {
    const std::string stagedEntry = apm::fs::joinPath(stagedDir, entry);
    const std::string baseEntry = apm::fs::joinPath(baseDir, entry);
    const std::string targetEntry = apm::fs::joinPath(targetDir, entry);

    struct stat stagedStat {};
    if (::lstat(stagedEntry.c_str(), &stagedStat) != 0) {
      if (errorMsg) {
        *errorMsg = "Failed to stat staged entry " + stagedEntry + ": " +
                    std::strerror(errno);
      }
      return false;
    }

    if (S_ISDIR(stagedStat.st_mode)) {
      if (!applyBindBackendRecursively(mountContext, stagedEntry, baseEntry,
                                       targetEntry, mountedNow, errorMsg)) {
        return false;
      }
      continue;
    }

    if (S_ISREG(stagedStat.st_mode)) {
      std::string localErr;
      if (!bindMountReadOnly(stagedEntry, targetEntry, &localErr)) {
        if (errorMsg)
          *errorMsg = localErr;
        return false;
      }
      mountedNow.push_back(targetEntry);
    }
  }

  return true;
}

bool applyBindMountBackendForTarget(const OverlayTarget &target,
                                    const std::string &mountPoint,
                                    const std::vector<OverlayLayer> &layers,
                                    std::string *errorMsg) {
  std::string localErr;
  if (!unmountTrackedBindMounts(target, &localErr)) {
    if (errorMsg)
      *errorMsg = localErr;
    return false;
  }

  if (layers.empty()) {
    if (errorMsg)
      errorMsg->clear();
    return true;
  }

  const std::string stagingRoot =
      "/mnt/ams-overlay-" + std::string(target.name);
  // A context= mount masks per-inode labels on both tmpfs and overlayfs.
  const bool perFile =
      std::any_of(layers.begin(), layers.end(), [](const OverlayLayer &layer) {
        return layer.contexts != nullptr;
      });
  const auto mountContext =
      perFile ? std::string{} : selinuxContextForTarget(target);
  if (!ensureTmpfsOverlayStagingRoot(stagingRoot, mountContext, &localErr)) {
    if (errorMsg)
      *errorMsg = localErr;
    return false;
  }

  const std::string targetRoot = apm::fs::joinPath(stagingRoot, target.name);
  const std::string stagedLayer = apm::fs::joinPath(targetRoot, "bind-layer");
  if (!resetOverlayScratchDir(stagedLayer, &localErr)) {
    if (errorMsg)
      *errorMsg = localErr;
    return false;
  }

  for (const auto &layer : layers) {
    if (!copyLayerIntoUpper(layer.path, stagedLayer, &localErr)) {
      if (errorMsg)
        *errorMsg = "Failed to stage bind layer for " +
                    std::string(target.name) + ": " + localErr;
      return false;
    }
  }

  const std::string baseTargetRoot = baseMirrorPath(target);
  relabelTreeForTarget(stagedLayer, selinuxContextForTarget(target));
  const std::vector<OverlayLayer> noOverrides;
  if (!alignStagedTreeLabels(stagedLayer, baseTargetRoot, target,
                             perFile ? layers : noOverrides, errorMsg))
    return false;

  std::vector<std::string> entries = apm::fs::listDir(stagedLayer, false);
  std::vector<std::string> mountedNow;
  auto rollback = [&]() {
    for (auto it = mountedNow.rbegin(); it != mountedNow.rend(); ++it) {
      std::string ignored;
      unmountPath(*it, &ignored);
    }
  };

  for (const auto &entry : entries) {
    const std::string stagedEntry = apm::fs::joinPath(stagedLayer, entry);
    const std::string baseEntry = apm::fs::joinPath(baseTargetRoot, entry);
    const std::string targetEntry = apm::fs::joinPath(mountPoint, entry);

    struct stat stagedStat {};
    if (::lstat(stagedEntry.c_str(), &stagedStat) != 0) {
      localErr = "Failed to stat staged entry " + stagedEntry + ": " +
                 std::strerror(errno);
      rollback();
      if (errorMsg)
        *errorMsg = localErr;
      return false;
    }

    if (S_ISDIR(stagedStat.st_mode)) {
      if (!apm::fs::isDirectory(baseEntry) || !apm::fs::isDirectory(targetEntry)) {
        localErr =
            "Bind backend requires existing top-level directories at " +
            baseEntry + " and " + targetEntry;
        rollback();
        if (errorMsg)
          *errorMsg = localErr;
        return false;
      }

      if (!applyBindBackendRecursively(mountContext, stagedEntry, baseEntry,
                                       targetEntry, mountedNow, &localErr)) {
        rollback();
        if (errorMsg)
          *errorMsg = localErr;
        return false;
      }
      continue;
    }

    if (S_ISREG(stagedStat.st_mode)) {
      if (!apm::fs::isFile(baseEntry) || !apm::fs::isFile(targetEntry)) {
        localErr = "Bind backend requires existing top-level files at " +
                   baseEntry + " and " + targetEntry;
        rollback();
        if (errorMsg)
          *errorMsg = localErr;
        return false;
      }
      if (!bindMountReadOnly(stagedEntry, targetEntry, &localErr)) {
        rollback();
        if (errorMsg)
          *errorMsg = localErr;
        return false;
      }
      mountedNow.push_back(targetEntry);
      continue;
    }

    if (!mountBindBackendSubdirOverlay(mountContext, stagedLayer,
                                       baseTargetRoot, mountPoint, mountedNow,
                                       &localErr)) {
      rollback();
      if (errorMsg)
        *errorMsg = "Failed to mount fallback read-only overlay for " +
                    mountPoint + ": " + localErr;
      return false;
    }
    break;
  }

  if (!saveBindMountState(target, mountedNow, &localErr)) {
    rollback();
    if (errorMsg)
      *errorMsg = localErr;
    return false;
  }

  apm::logger::info("AMS overlay: mounted " + mountPoint +
                    " using bind backend");
  if (errorMsg)
    errorMsg->clear();
  return true;
}

} // namespace

namespace apm::ams {

static std::string formatModuleEvent(const std::string &message) {
  return "[" + makeIsoTimestamp() + "] " + message + "\n";
}

static void reportInstallStage(const ModuleInstallLog &log,
                               const std::string &message) {
  if (log)
    log(formatModuleEvent(message));
}

// Follow only new output, keeping the shell's normal log redirection. A hook
// can leave background processes writing to the log after the shell exits.
static int runWithLiveLog(const std::string &command,
                          const std::string &logPath,
                          const ModuleInstallLog &log) {
  const int flags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
  const int fd = ::open(logPath.c_str(), flags);
  if (fd < 0)
    return ::system(command.c_str());

  struct stat st{};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    ::close(fd);
    return ::system(command.c_str());
  }

  off_t offset = st.st_size;
  bool needsNewline = false;
  auto drain = [&]() {
    if (::fstat(fd, &st) != 0)
      return;
    const off_t end = st.st_size;
    if (end < offset)
      offset = 0;
    while (offset < end) {
      char buf[4096];
      const auto size = std::min<off_t>(sizeof(buf), end - offset);
      const ssize_t n = ::pread(fd, buf, size, offset);
      if (n < 0 && errno == EINTR)
        continue;
      if (n <= 0)
        break;
      offset += n;
      log(std::string(buf, n));
      needsNewline = buf[n - 1] != '\n';
    }
  };

  std::future<int> script;
  try {
    script = std::async(std::launch::async, ::system, command.c_str());
  } catch (const std::system_error &) {
    ::close(fd);
    return ::system(command.c_str());
  }
  while (script.wait_for(std::chrono::milliseconds(100)) ==
         std::future_status::timeout)
    drain();
  const int rc = script.get();
  drain();
  ::close(fd);
  if (needsNewline)
    log("\n");
  return rc;
}

ModuleManager::ModuleManager()
    : modulesRoot_(apm::config::getModulesDir()),
      logsRoot_(apm::config::getModuleLogsDir()) {
  apm::fs::createDirs(modulesRoot_);
  apm::fs::createDirs(logsRoot_);
}

ModuleManager::~ModuleManager() { stopPartitionMonitor(); }

std::string ModuleManager::modulePath(const std::string &name) const {
  return apm::fs::joinPath(modulesRoot_, name);
}

std::string ModuleManager::moduleLogPath(const std::string &name) const {
  return apm::fs::joinPath(logsRoot_, name + ".log");
}

bool ModuleManager::extractZip(const std::string &zipPath,
                               const std::string &dest,
                               std::string *errorMsg) const {
  if (!ensureDir(dest)) {
    if (errorMsg)
      *errorMsg = "Failed to create temp directory: " + dest;
    return false;
  }

  std::ostringstream cmd;
  cmd << "unzip -oq '" << shellEscapeSingleQuotes(zipPath) << "' -d '"
      << shellEscapeSingleQuotes(dest) << "'";

  if (!runCommand(cmd.str(), errorMsg)) {
    return false;
  }

  return true;
}

std::string ModuleManager::makeTempDir(const std::string &tag) const {
  using namespace std::chrono;
  static std::uint64_t counter = 0;
  auto now = duration_cast<microseconds>(steady_clock::now().time_since_epoch())
                 .count();
  std::ostringstream name;
  name << "ams-" << tag << "-" << now << "-" << ++counter;
  auto path = apm::fs::joinPath(apm::config::getCacheDir(), name.str());
  if (!ensureDir(path))
    return {};
  return path;
}

void ModuleManager::logModuleEvent(const std::string &name,
                                   const std::string &message,
                                   const ModuleInstallLog &log) const {
  apm::fs::createDirs(logsRoot_);
  const std::string line = formatModuleEvent(message);
  apm::fs::appendFile(moduleLogPath(name), line);
  apm::logger::info("AMS(" + name + "): " + message);
  if (log)
    log(line);
}

bool ModuleManager::installFromZip(const std::string &zipPath,
                                   ModuleOperationResult &out,
                                   const ModuleInstallLog &log) {
  out = ModuleOperationResult{};
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  if (zipPath.empty()) {
    out.message = "Module zip path is empty";
    return false;
  }
  if (!isRegularFile(zipPath)) {
    out.message = "Module zip not found: " + zipPath;
    return false;
  }

  std::string tempDir = makeTempDir("zip");
  if (tempDir.empty()) {
    out.message = "Failed to create temporary directory";
    return false;
  }
  ScopedTempDir cleanupTemp(tempDir);

  reportInstallStage(log, "Extracting " + zipPath);
  if (!extractZip(zipPath, tempDir, &out.message)) {
    return false;
  }

  reportInstallStage(log, "Checking module-info.json and overlay directory");
  std::string moduleRoot = tempDir;
  std::string infoPath = apm::fs::joinPath(moduleRoot, "module-info.json");
  if (!isRegularFile(infoPath)) {
    auto entries = apm::fs::listDir(tempDir, false);
    if (entries.size() == 1) {
      std::string candidate = apm::fs::joinPath(tempDir, entries[0]);
      std::string nestedInfo = apm::fs::joinPath(candidate, "module-info.json");
      if (pathNodeKindNoFollow(candidate) == PathNodeKind::Directory &&
          isRegularFile(nestedInfo)) {
        moduleRoot = candidate;
        infoPath = nestedInfo;
      }
    }
  }

  ModuleInfo info;
  std::string err;
  if (!readModuleInfoFile(infoPath, info, &err)) {
    out.message = err;
    return false;
  }

  std::string overlayRoot = apm::fs::joinPath(moduleRoot, "overlay");
  if (!apm::fs::isDirectory(overlayRoot)) {
    out.message = "Module overlay directory missing";
    return false;
  }

  // An archive must never supply its own boot-time activation receipt.
  if (!clearPolicyReady(moduleRoot)) {
    out.message = "Failed to clear archived SELinux boot state";
    return false;
  }

  reportInstallStage(log, "Installing module '" + info.name + "'");
  std::string finalPath = modulePath(info.name);
  apm::fs::removeDirRecursive(finalPath);

  apm::fs::createDirs(modulesRoot_);
  if (::rename(moduleRoot.c_str(), finalPath.c_str()) != 0) {
    out.message = std::string("Failed to move module into place: ") +
                  std::strerror(errno);
    return false;
  }

  // moduleRoot has been moved; prevent cleanup from deleting the new root.
  cleanupTemp.release();
  apm::fs::removeDirRecursive(tempDir);

  std::string workDir = apm::fs::joinPath(finalPath, "workdir");
  apm::fs::createDirs(workDir);
  for (const auto &target : kOverlayTargets) {
    apm::fs::createDirs(apm::fs::joinPath(workDir, target.name));
  }

  ModuleState state;
  state.enabled = true;
  state.installedAt = makeIsoTimestamp();
  state.updatedAt = state.installedAt;
  state.lastError.clear();

  if (!writeState(finalPath, state, &err)) {
    out.message = err;
    return false;
  }

  logModuleEvent(info.name, "Installed module from " + zipPath, log);

  if (info.runInstallSh) {
    const std::string installScript = apm::fs::joinPath(finalPath, "install.sh");
    std::string installErr;
    if (!runScript(installScript, info.name, false, log, true, &installErr)) {
      const std::string scriptFailure =
          installErr.empty() ? "install.sh failed during module install"
                             : installErr;
      reportInstallStage(log, "Rolling back module '" + info.name + "'");
      const bool removedModule = apm::fs::removeDirRecursive(finalPath);
      const bool removedLog = apm::fs::removeFile(moduleLogPath(info.name));

      std::string rollbackErr;
      if (!applyEnabledModules(&rollbackErr) && !rollbackErr.empty()) {
        apm::logger::warn("AMS rollback: failed to rebuild overlays after "
                          "install.sh failure for " +
                          info.name + ": " + rollbackErr);
      }

      std::ostringstream message;
      message << scriptFailure << "; module installation rolled back";
      if (!removedModule)
        message << "; rollback failed to remove module directory";
      if (!removedLog)
        message << "; rollback failed to remove module log";
      if (!rollbackErr.empty())
        message << "; overlay rebuild warning: " << rollbackErr;
      out.message = message.str();
      return false;
    }
  }

  reportInstallStage(log, "Rebuilding overlays");
  if (!applyEnabledModules(&err)) {
    state.lastError = err;
    writeState(finalPath, state, nullptr);
    out.message = err;
    return false;
  }

  out.ok = true;
  out.message = "Installed module '" + info.name + "'";
  if (policyReady(finalPath))
    runLifecycleScripts(info, finalPath, log);
  else
    out.message += ". Reboot to activate SELinux policy and module";
  return true;
}

bool ModuleManager::loadModule(const std::string &name, ModuleInfo &info,
                               ModuleState &state,
                               std::string *errorMsg) const {
  std::string dir = modulePath(name);
  if (!apm::fs::isDirectory(dir)) {
    if (errorMsg)
      *errorMsg = "Module not found: " + name;
    return false;
  }

  std::string infoPath = apm::fs::joinPath(dir, "module-info.json");
  if (!readModuleInfoFile(infoPath, info, errorMsg))
    return false;

  std::string statePath = apm::fs::joinPath(dir, "state.json");
  if (!readModuleState(statePath, state, errorMsg))
    return false;

  if (state.installedAt.empty())
    state.installedAt = makeIsoTimestamp();
  return true;
}

bool ModuleManager::writeState(const std::string &moduleDir, ModuleState &state,
                               std::string *errorMsg) const {
  state.updatedAt = makeIsoTimestamp();
  std::string path = apm::fs::joinPath(moduleDir, "state.json");
  return writeModuleState(path, state, errorMsg);
}

bool ModuleManager::enableModule(const std::string &name,
                                 ModuleOperationResult &out) {
  out = ModuleOperationResult{};
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  ModuleInfo info;
  ModuleState state;
  std::string err;
  if (!loadModule(name, info, state, &err)) {
    out.message = err;
    return false;
  }
  if (state.enabled) {
    if (!applyEnabledModules(&err)) {
      out.message = err;
      return false;
    }
    out.ok = true;
    out.message = "Module already enabled; overlays refreshed";
    return true;
  }

  state.enabled = true;
  state.lastError.clear();
  std::string dir = modulePath(name);
  if (!writeState(dir, state, &err)) {
    out.message = err;
    return false;
  }

  logModuleEvent(name, "Module enabled");

  if (!applyEnabledModules(&err)) {
    state.lastError = err;
    writeState(dir, state, nullptr);
    out.message = err;
    return false;
  }

  out.ok = true;
  out.message = "Module enabled";
  if (policyReady(dir))
    runLifecycleScripts(info, dir);
  else
    out.message += ". Reboot to activate SELinux policy and module";
  return true;
}

bool ModuleManager::disableModule(const std::string &name,
                                  ModuleOperationResult &out) {
  out = ModuleOperationResult{};
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  ModuleInfo info;
  ModuleState state;
  std::string err;
  if (!loadModule(name, info, state, &err)) {
    out.message = err;
    return false;
  }
  if (!state.enabled) {
    out.ok = true;
    out.message = "Module already disabled";
    return true;
  }

  state.enabled = false;
  std::string dir = modulePath(name);
  if (!writeState(dir, state, &err)) {
    out.message = err;
    return false;
  }

  logModuleEvent(name, "Module disabled");

  if (!applyEnabledModules(&err)) {
    state.lastError = err;
    writeState(dir, state, nullptr);
    out.message = err;
    return false;
  }

  out.ok = true;
  out.message = "Module disabled";
  if (hasModulePolicy(dir) && policyReady(dir))
    out.message += ". Loaded SELinux rules remain until reboot";
  return true;
}

bool ModuleManager::removeModule(const std::string &name,
                                 ModuleOperationResult &out) {
  out = ModuleOperationResult{};
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  ModuleInfo info;
  ModuleState state;
  std::string err;
  if (!loadModule(name, info, state, &err)) {
    out.message = err;
    return false;
  }

  if (state.enabled) {
    ModuleOperationResult dummy;
    disableModule(name, dummy);
  }

  std::string dir = modulePath(name);
  const bool policyLoaded = hasModulePolicy(dir) && policyReady(dir);
  apm::fs::removeDirRecursive(dir);
  apm::fs::removeFile(moduleLogPath(name));

  logModuleEvent(name, "Module removed");

  applyEnabledModules(nullptr);

  out.ok = true;
  out.message = "Module removed";
  if (policyLoaded)
    out.message += ". Loaded SELinux rules remain until reboot";
  return true;
}

bool ModuleManager::ensureRuntimeDirs(std::string *errorMsg) const {
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  if (!ensureDir(apm::config::getModuleRuntimeDir())) {
    if (errorMsg)
      *errorMsg = "Failed to create runtime dir: " +
                  apm::config::getModuleRuntimeDir();
    return false;
  }
  if (!ensureDir(apm::config::getModuleRuntimeUpperDir())) {
    if (errorMsg)
      *errorMsg = "Failed to create runtime upper dir";
    return false;
  }
  if (!ensureDir(apm::config::getModuleRuntimeWorkDir())) {
    if (errorMsg)
      *errorMsg = "Failed to create runtime work dir";
    return false;
  }
  if (!ensureDir(apm::config::getModuleRuntimeBaseDir())) {
    if (errorMsg)
      *errorMsg = "Failed to create runtime base dir";
    return false;
  }
  for (const auto &target : kOverlayTargets) {
    if (!ensureDir(apm::fs::joinPath(apm::config::getModuleRuntimeUpperDir(),
                                     target.name))) {
      if (errorMsg)
        *errorMsg =
            "Failed to prepare upper dir for " + std::string(target.name);
      return false;
    }
    if (!ensureDir(apm::fs::joinPath(apm::config::getModuleRuntimeWorkDir(),
                                     target.name))) {
      if (errorMsg)
        *errorMsg =
            "Failed to prepare work dir for " + std::string(target.name);
      return false;
    }
    if (!ensureDir(apm::fs::joinPath(apm::config::getModuleRuntimeBaseDir(),
                                     target.name))) {
      if (errorMsg)
        *errorMsg =
            "Failed to prepare base dir for " + std::string(target.name);
      return false;
    }
  }
  return true;
}

ModuleManager::OverlayStacks ModuleManager::buildOverlayStacks() const {
  OverlayStacks stacks;

  std::vector<std::string> modules = apm::fs::listDir(modulesRoot_, false);
  for (const auto &name : modules) {
    std::string dir = modulePath(name);
    if (!apm::fs::isDirectory(dir))
      continue;

    ModuleInfo info;
    ModuleState state;
    if (!loadModule(name, info, state, nullptr))
      continue;

    if (!state.enabled || !info.mount || !policyReady(dir))
      continue;

    FileContexts contexts;
    if (hasModulePolicy(dir)) {
      ModulePolicy policy;
      std::string error;
      if (!readModulePolicy(dir, policy, error)) {
        apm::logger::error("AMS: " + error);
        continue;
      }
      if (!policy.fileContexts.empty()) {
        contexts = openFileContexts(policy.fileContexts);
        if (!contexts) {
          logModuleEvent(name, "Failed to read SELinux file_contexts");
          continue;
        }
      }
    }

    std::string overlayRoot = apm::fs::joinPath(dir, "overlay");
    if (!apm::fs::isDirectory(overlayRoot))
      continue;

    for (const auto &target : kOverlayTargets) {
      std::string subdir =
          apm::fs::joinPath(overlayRoot, std::string(target.name));
      if (apm::fs::isDirectory(subdir)) {
        stacks[target.name].push_back({subdir, contexts});
      }
    }
  }

  return stacks;
}

bool ModuleManager::applyOverlayForTarget(
    std::size_t targetIndex, const std::vector<OverlayLayer> &layers,
    std::string *errorMsg) {
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  if (targetIndex >= std::size(kOverlayTargets)) {
    if (errorMsg)
      *errorMsg = "Invalid overlay target index";
    return false;
  }

  const auto &target = kOverlayTargets[targetIndex];
  std::string localErr;

  if (!ensureRuntimeDirs(&localErr)) {
    apm::logger::error("AMS overlay: " + localErr);
    if (errorMsg)
      *errorMsg = localErr;
    return false;
  }

  const auto candidates = mountCandidatesForTarget(target);
  std::string firstErr;
  bool triedAnyMountedCandidate = false;

  for (const auto &mountPoint : candidates) {
    if (!isOverlayCandidateReady(target, mountPoint)) {
      apm::logger::info("AMS overlay: deferring " + mountPoint +
                        " until partition is mounted");
      continue;
    }
    triedAnyMountedCandidate = true;
    apm::logger::info("AMS overlay: trying target '" + mountPoint +
                      "' for " + std::string(target.name));

    auto failCandidate = [&](const std::string &stage,
                             const std::string &detail) {
      std::string msg = stage + ": " + detail;
      if (firstErr.empty())
        firstErr = msg;
      apm::logger::warn("AMS overlay: candidate " + mountPoint + " failed at " +
                        stage + ": " + detail);
    };

    if (!ensureBaseMirrorForTarget(target, mountPoint, &localErr)) {
      failCandidate("pre-base", localErr);
      continue;
    }

    std::string mountType;
    const bool overlayActive =
        readMountType(mountPoint, mountType) && mountType == "overlay";

    if (overlayActive) {
      if (!mountBaseOnly(target, mountPoint, &localErr)) {
        failCandidate("pre-restore-base", localErr);
        continue;
      }
    }

    if (!applyBindMountBackendForTarget(target, mountPoint, layers, &localErr)) {
      failCandidate("bind-backend", localErr);
      continue;
    }
    apm::logger::info("AMS overlay updated for " + mountPoint);
    if (errorMsg)
      errorMsg->clear();
    return true;
  }

  if (!triedAnyMountedCandidate) {
    if (errorMsg)
      errorMsg->clear();
    return true;
  }

  if (errorMsg) {
    *errorMsg = firstErr.empty() ? "Overlay mount failed for target " +
                                       std::string(target.name)
                                 : firstErr;
  }
  return false;
}

bool ModuleManager::rebuildOverlays(std::string *errorMsg) {
  if (!ensureRuntimeDirs(errorMsg))
    return false;

  OverlayStacks stacks = buildOverlayStacks();
  bool ok = true;
  std::string firstErr;

  for (std::size_t idx = 0; idx < std::size(kOverlayTargets); ++idx) {
    std::vector<OverlayLayer> layers;
    auto it = stacks.find(kOverlayTargets[idx].name);
    if (it != stacks.end())
      layers = it->second;

    std::string perErr;
    if (!applyOverlayForTarget(idx, layers, &perErr)) {
      ok = false;
      if (firstErr.empty() && !perErr.empty())
        firstErr = perErr;
      else if (perErr.empty() && firstErr.empty())
        firstErr = "Overlay apply failed for " +
                   effectiveMountPoint(kOverlayTargets[idx]);
    }
  }

  if (errorMsg) {
    if (!firstErr.empty())
      *errorMsg = firstErr;
    else
      errorMsg->clear();
  }

  return ok;
}

bool ModuleManager::runScript(const std::string &path,
                              const std::string &moduleName, bool background,
                              const ModuleInstallLog &log, bool requireExists,
                              std::string *errorMsg) const {
  if (!isRegularFile(path)) {
    if (requireExists) {
      std::string msg = "Required script missing: " + path;
      logModuleEvent(moduleName, msg, log);
      if (errorMsg)
        *errorMsg = msg;
      return false;
    }
    return true;
  }

  std::string logPath = moduleLogPath(moduleName);
  std::ostringstream cmd;
  cmd << "/system/bin/sh '" << shellEscapeSingleQuotes(path) << "' >>'"
      << shellEscapeSingleQuotes(logPath) << "' 2>&1";
  if (background)
    cmd << " &";

  if (apm::logger::isDebugEnabled()) {
    apm::logger::debug(std::string(kLogFileTag) + ": runScript module='" +
                       moduleName + "' cmd='" + cmd.str() + "'");
  }

  reportInstallStage(log, (background ? "Starting " : "Running ") + path);
  const int rc = log && !background ? runWithLiveLog(cmd.str(), logPath, log)
                                    : ::system(cmd.str().c_str());
  if (apm::logger::isDebugEnabled()) {
    apm::logger::debug(std::string(kLogFileTag) +
                       ": runScript result module='" + moduleName +
                       "' rc=" + std::to_string(rc));
  }
  if (rc != 0) {
    std::string msg = "Script failed: " + path + " (rc=" + std::to_string(rc) + ")";
    logModuleEvent(moduleName, msg, log);
    if (errorMsg)
      *errorMsg = msg;
    return false;
  }

  logModuleEvent(
      moduleName,
      "Executed script: " + path + (background ? " (background)" : ""), log);
  if (errorMsg)
    errorMsg->clear();
  return true;
}

bool ModuleManager::runLifecycleScripts(const ModuleInfo &info,
                                        const std::string &moduleDir,
                                        const ModuleInstallLog &log) const {
  bool ok = true;
  if (info.runPostFsData) {
    std::string script = apm::fs::joinPath(moduleDir, "post-fs-data.sh");
    ok &= runScript(script, info.name, false, log);
  }
  if (info.runService) {
    std::string script = apm::fs::joinPath(moduleDir, "service.sh");
    ok &= runScript(script, info.name, true, log);
  }
  return ok;
}

bool ModuleManager::applyEnabledModules(std::string *errorMsg) {
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  return rebuildOverlays(errorMsg);
}

void ModuleManager::startEnabledModules() {
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  auto modules = apm::fs::listDir(modulesRoot_, false);
  for (const auto &name : modules) {
    ModuleInfo info;
    ModuleState state;
    if (!loadModule(name, info, state, nullptr))
      continue;
    if (!state.enabled || !policyReady(modulePath(name)))
      continue;
    runLifecycleScripts(info, modulePath(name));
  }
}

bool ModuleManager::listModules(std::vector<ModuleStatusEntry> &out,
                                std::string *errorMsg) const {
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  out.clear();
  auto modules = apm::fs::listDir(modulesRoot_, false);
  for (const auto &name : modules) {
    ModuleInfo info;
    ModuleState state;
    if (!loadModule(name, info, state, errorMsg))
      return false;
    ModuleStatusEntry entry;
    entry.info = info;
    entry.state = state;
    entry.path = modulePath(name);
    out.push_back(std::move(entry));
  }
  if (errorMsg)
    errorMsg->clear();
  return true;
}

void ModuleManager::monitorPartitions() {
  using namespace std::chrono_literals;
  std::set<std::size_t> observed;

  constexpr int kMaxIterations = 30;
  constexpr auto kSleep = 5s;

  for (int attempt = 0; attempt < kMaxIterations && !monitorStop_.load();
       ++attempt) {
    OverlayStacks stacks;
    {
      std::lock_guard<std::recursive_mutex> lock(mutex_);
      stacks = buildOverlayStacks();
    }

    for (std::size_t idx = 0; idx < std::size(kOverlayTargets); ++idx) {
      if (observed.count(idx))
        continue;
      if (hasTrackedBindMounts(kOverlayTargets[idx])) {
        observed.insert(idx);
        continue;
      }
      if (isOverlayMounted(kOverlayTargets[idx])) {
        observed.insert(idx);
        continue;
      }
      const auto candidates = mountCandidatesForTarget(kOverlayTargets[idx]);
      std::string mountPoint =
          candidates.empty() ? kOverlayTargets[idx].mountPoint : candidates[0];
      bool candidateMounted = false;
      for (const auto &candidate : candidates) {
        if (isOverlayCandidateReady(kOverlayTargets[idx], candidate)) {
          mountPoint = candidate;
          candidateMounted = true;
          break;
        }
      }
      if (!candidateMounted)
        continue;

      std::vector<OverlayLayer> layers;
      auto it = stacks.find(kOverlayTargets[idx].name);
      if (it != stacks.end())
        layers = it->second;

      std::string err;
      if (!applyOverlayForTarget(idx, layers, &err)) {
        apm::logger::error(
            "Partition monitor: failed to apply overlay for " +
            mountPoint +
            (err.empty() ? "" : (": " + err)));
      }
      observed.insert(idx);
    }

    if (observed.size() == std::size(kOverlayTargets) || monitorStop_.load())
      break;

    std::this_thread::sleep_for(kSleep);
  }

  std::lock_guard<std::recursive_mutex> lock(mutex_);
  monitorRunning_ = false;
}

void ModuleManager::startPartitionMonitor() {
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  if (monitorRunning_)
    return;

  monitorStop_.store(false);
  monitorRunning_ = true;
  monitorThread_ = std::thread([this]() { monitorPartitions(); });
}

void ModuleManager::stopMonitorLocked() { monitorStop_.store(true); }

void ModuleManager::stopPartitionMonitor() {
  std::thread worker;
  {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    stopMonitorLocked();
    worker.swap(monitorThread_);
    monitorRunning_ = false;
  }

  if (worker.joinable())
    worker.join();
}

bool ModuleManager::incrementBootCounter(const std::string &path,
                                         std::uint64_t *newValue) {
  std::uint64_t current = getBootCounter(path);
  if (current == UINT64_MAX)
    current = 0;
  ++current;

  if (!apm::fs::writeFile(path, std::to_string(current), true))
    return false;

  ::chmod(path.c_str(), 0600);
  if (newValue)
    *newValue = current;
  return true;
}

std::uint64_t ModuleManager::getBootCounter(const std::string &path) {
  std::string raw;
  if (!apm::fs::readFile(path, raw))
    return 0;

  errno = 0;
  char *end = nullptr;
  unsigned long long val = std::strtoull(raw.c_str(), &end, 10);
  if (errno != 0 || end == raw.c_str())
    return 0;
  return static_cast<std::uint64_t>(val);
}

bool ModuleManager::resetBootCounter(const std::string &path) {
  if (!apm::fs::writeFile(path, "0", true))
    return false;
  ::chmod(path.c_str(), 0600);
  return true;
}

std::uint64_t ModuleManager::getBootThreshold(const std::string &path,
                                              std::uint64_t defaultValue) {
  std::string raw;
  if (!apm::fs::readFile(path, raw))
    return defaultValue;

  errno = 0;
  char *end = nullptr;
  unsigned long long val = std::strtoull(raw.c_str(), &end, 10);
  if (errno != 0 || end == raw.c_str())
    return defaultValue;
  return val == 0 ? defaultValue : static_cast<std::uint64_t>(val);
}

bool ModuleManager::enterSafeMode(const std::string &path) {
  if (!apm::fs::writeFile(path, "1", true))
    return false;
  ::chmod(path.c_str(), 0600);
  return true;
}

bool ModuleManager::isSafeModeActive(const std::string &path) {
  return apm::fs::isFile(path);
}

bool ModuleManager::clearSafeMode(const std::string &path) {
  return apm::fs::removeFile(path);
}

} // namespace apm::ams
