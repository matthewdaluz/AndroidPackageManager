/*
 * APM - Android Package Manager
 *
 * Skidworks Open-Engineering - Software Branch
 * Copyright (C) 2027 Skidworks Open-Engineering
 *
 * File: install_manager.cpp
 * Purpose: Implement package downloading, dependency resolution, and
 * install/remove/upgrade workflows.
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

#include "install_manager.hpp"

#include "config.hpp"
#include "control_parser.hpp"
#include "deb_extractor.hpp"
#include "dependency.hpp"
#include "downloader.hpp"
#include "export_path.hpp"
#include "fs.hpp"
#include "logger.hpp"
#include "md5.hpp"
#include "repo_index.hpp"
#include "sha256.hpp"
#include "status_db.hpp"
#include "security.hpp"
#include "tar_extractor.hpp"
#include "gpg_verify.hpp"

#include <cstdio>
#include <dirent.h>
#include <fcntl.h>
#include <iterator>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <grp.h>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace apm::install {

using apm::repo::PackageEntry;
using apm::repo::PackageList;
using apm::repo::RepoIndexList;

namespace {
constexpr const char *kLegacyTermuxPrefix =
    "/data/data/com.termux/files/usr";
}

// ---------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------

static std::string makeDebFileName(const PackageEntry &pkg) {
  // e.g. nano_7.2_arm64.deb
  std::string name = pkg.packageName;
  if (!pkg.version.empty()) {
    name += "_" + pkg.version;
  }
  if (!pkg.architecture.empty()) {
    name += "_" + pkg.architecture;
  }
  name += ".deb";
  return name;
}

static bool startsWith(const std::string &s, const std::string &prefix) {
  return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

static bool hasPathPrefixBoundary(const std::string &path,
                                  const std::string &prefix) {
  if (!startsWith(path, prefix)) {
    return false;
  }
  return path.size() == prefix.size() || prefix.back() == '/' ||
         path[prefix.size()] == '/';
}

static bool hasSuffix(const std::string &s, const std::string &suffix) {
  if (s.size() < suffix.size())
    return false;
  return s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

static bool isSafeFilenameComponent(const std::string &value,
                                    bool allowUnderscore) {
  for (unsigned char c : value) {
    if (std::isalnum(c) || c == '.' || c == '+' || c == '-' || c == '~' ||
        c == ':' || (allowUnderscore && c == '_')) {
      continue;
    }
    return false;
  }
  return true;
}

// Normalize hex for comparison (strip whitespace, lowercase).
static std::string normalizeHex(const std::string &hex) {
  std::string out;
  out.reserve(hex.size());
  for (char c : hex) {
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
      continue;
    out.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return out;
}

static bool lookupShellGroup(gid_t &gidOut) {
  errno = 0;
  struct group *shellGroup = ::getgrnam("shell");
  if (!shellGroup) {
    return false;
  }
  gidOut = shellGroup->gr_gid;
  return true;
}

struct ShellAccessContext {
  bool haveShellGid = false;
  gid_t shellGid = 0;
};

static const ShellAccessContext &shellAccessContext() {
  static const ShellAccessContext ctx = [] {
    ShellAccessContext value;
    value.haveShellGid = lookupShellGroup(value.shellGid);
    return value;
  }();
  return ctx;
}

static mode_t shellReadableMode(mode_t rawMode, bool isDir) {
  mode_t mode = rawMode & 07777;
  if (mode == 0) {
    mode = isDir ? 0755 : 0644;
  }

  if (isDir) {
    mode |= S_IRGRP | S_IXGRP;
  } else if ((mode & S_IRUSR) != 0) {
    mode |= S_IRGRP;
  }

  if ((mode & S_IWUSR) != 0) {
    mode |= S_IWGRP;
  }
  if (!isDir && (mode & S_IXUSR) != 0) {
    mode |= S_IXGRP;
  }
  return mode;
}

static void normalizeShellReadablePath(const std::string &path) {
  struct stat st{};
  if (::lstat(path.c_str(), &st) != 0) {
    return;
  }
  if (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode)) {
    return;
  }

  const auto &ctx = shellAccessContext();
  if (ctx.haveShellGid) {
    ::chown(path.c_str(), 0, ctx.shellGid);
  }

  ::chmod(path.c_str(), shellReadableMode(st.st_mode, S_ISDIR(st.st_mode)));
}

static bool ensureDirectoryMode(const std::string &path, mode_t mode) {
  const mode_t normalizedMode = (mode & 07777) != 0 ? (mode & 07777) : 0755;
  if (!apm::fs::createDirs(path, static_cast<unsigned int>(normalizedMode))) {
    return false;
  }

  if (::chmod(path.c_str(), normalizedMode) != 0) {
    apm::logger::warn("install_manager: chmod failed for directory " + path +
                      ": " + std::strerror(errno));
    return false;
  }

  normalizeShellReadablePath(path);
  return true;
}

static bool rewriteLegacyTermuxScriptContent(const std::string &src,
                                             const struct stat &st,
                                             std::string &rewritten) {
  rewritten.clear();

  if (!S_ISREG(st.st_mode) || (st.st_mode & 0111) == 0) {
    return false;
  }

  std::string content;
  if (!apm::fs::readFile(src, content) || content.size() < 2 ||
      content[0] != '#' || content[1] != '!') {
    return false;
  }

  const std::string legacyPrefix = kLegacyTermuxPrefix;
  const std::string currentPrefix = apm::config::getTermuxPrefix();
  if (content.find(legacyPrefix) == std::string::npos) {
    return false;
  }

  rewritten = content;
  std::size_t pos = 0;
  while ((pos = rewritten.find(legacyPrefix, pos)) != std::string::npos) {
    rewritten.replace(pos, legacyPrefix.size(), currentPrefix);
    pos += currentPrefix.size();
  }
  return true;
}

// Validate a downloaded .deb against checksums provided in Packages.
// Prefers SHA256; if that mismatches and an MD5sum is present, fallback to MD5.
static bool verifyDebSha256(const PackageEntry &pkg, const std::string &debPath,
                            std::string *errorMsg) {
  // Compute SHA256 if available in metadata
  if (!pkg.sha256.empty()) {
    std::string computed;
    std::string hashErr;
    if (!apm::crypto::sha256File(debPath, computed, &hashErr)) {
      std::string msg =
          "Failed to compute SHA256 for " + debPath + ": " + hashErr;
      if (errorMsg)
        *errorMsg = msg;
      apm::logger::error("verifyDebSha256: " + msg);
      return false;
    }

    const std::string expected = normalizeHex(pkg.sha256);
    const std::string actual = normalizeHex(computed);

    if (expected == actual) {
      apm::logger::info("verifyDebSha256: ok for " + pkg.packageName + " (" +
                        debPath + ")");
      return true;
    }

    // SHA256 mismatch – attempt MD5 fallback if available
    apm::logger::warn("verifyDebSha256: SHA256 mismatch for " +
                      pkg.packageName + ", trying MD5 fallback");
  }

  // MD5 fallback if Packages provided MD5sum
  auto it = pkg.rawFields.find("MD5sum");
  if (it != pkg.rawFields.end() && !it->second.empty()) {
    std::string md5Hex;
    std::string md5Err;
    if (!apm::crypto::md5File(debPath, md5Hex, &md5Err)) {
      std::string msg = "Failed to compute MD5 for " + debPath + ": " + md5Err;
      if (errorMsg)
        *errorMsg = msg;
      apm::logger::error("verifyDebSha256: " + msg);
      return false;
    }

    const std::string expectedMd5 = normalizeHex(it->second);
    const std::string actualMd5 = normalizeHex(md5Hex);
    if (expectedMd5 == actualMd5) {
      apm::logger::warn("verifyDebSha256: accepting MD5 fallback for " +
                        pkg.packageName + " (checksum matched)");
      return true;
    }

    std::string msg = "Checksum mismatch for " + pkg.packageName + " (" +
                      debPath + "): SHA256 and MD5 both failed";
    if (errorMsg) {
      *errorMsg = msg + " (cached file removed; re-run to fetch a fresh copy)";
    }
    apm::logger::error("verifyDebSha256: " + msg);
    apm::fs::removeFile(debPath);
    return false;
  }

  // No MD5 available and either no SHA256 present or it mismatched
  std::string msg;
  if (pkg.sha256.empty()) {
    msg = "Packages metadata missing SHA256/MD5 for " + pkg.packageName;
  } else {
    msg = "SHA256 mismatch for " + pkg.packageName +
          " and no MD5 fallback available";
  }
  if (errorMsg)
    *errorMsg = msg + " (cached file removed; re-run to fetch a fresh copy)";
  apm::logger::error("verifyDebSha256: " + msg);
  apm::fs::removeFile(debPath);
  return false;
}

// -----------------------------
// .deb signature verification
// -----------------------------

// Signature cache entry stored in JSON; keyed by deb SHA256 hex.
struct SigCacheEntry {
  std::string sha256;         // cache key (same as map key)
  std::string sigType;        // "asc" or "gpg"
  std::string sigSource;      // "repo" (downloaded) or "local"
  std::string sigPath;        // local path to the signature file
  std::string verifiedBy;     // fingerprint or key identifier if available (optional)
};

static std::string sigCachePath() {
  return apm::fs::joinPath(apm::config::getPkgsDir(), "sig-cache.json");
}

static bool loadSigCache(std::unordered_map<std::string, SigCacheEntry> &out) {
  out.clear();
  std::string raw;
  if (!apm::fs::readFile(sigCachePath(), raw)) return false;
  // Minimal JSON parser for expected structure: { "sha256": { ...entry... }, ... }
  // We avoid external deps; the format is simple and generated by storeSigCache.
  // Parse by finding object entries delineated by quotes and braces.
  std::istringstream in(raw);
  std::string s((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  auto nextString = [&](std::size_t &i) -> std::string {
    while (i < s.size() && s[i] != '"') ++i;
    if (i >= s.size()) return {};
    std::size_t start = ++i;
    while (i < s.size() && s[i] != '"') ++i;
    if (i >= s.size()) return {};
    std::string outStr = s.substr(start, i - start);
    ++i;
    return outStr;
  };
  std::size_t i = 0;
  // Expect '{'
  while (i < s.size()) {
    if (s[i] == '"') {
      std::string keySha = nextString(i);
      if (keySha.empty()) break;
      // Seek ':' then '{'
      while (i < s.size() && s[i] != '{') ++i;
      if (i >= s.size()) break;
      ++i; // enter object
      SigCacheEntry entry; entry.sha256 = keySha;
      // Parse object fields until '}'
      while (i < s.size() && s[i] != '}') {
        std::string field = nextString(i);
        // seek ':'
        while (i < s.size() && s[i] != ':') ++i;
        if (i < s.size()) ++i;
        // parse value (string expected)
        std::string value = nextString(i);
        if (field == "sigType") entry.sigType = value;
        else if (field == "sigSource") entry.sigSource = value;
        else if (field == "sigPath") entry.sigPath = value;
        else if (field == "verifiedBy") entry.verifiedBy = value;
        // skip to next comma or closing brace
        while (i < s.size() && s[i] != ',' && s[i] != '}') ++i;
        if (i < s.size() && s[i] == ',') ++i;
      }
      if (i < s.size() && s[i] == '}') ++i;
      out[keySha] = entry;
    } else {
      ++i;
    }
  }
  return true;
}

static void storeSigCache(const std::unordered_map<std::string, SigCacheEntry> &map) {
  std::ostringstream out;
  out << "{\n";
  bool first = true;
  for (const auto &kv : map) {
    if (!first) out << ",\n";
    first = false;
    const auto &e = kv.second;
    out << "  \"" << kv.first << "\": {\n"
        << "    \"sigType\": \"" << e.sigType << "\",\n"
        << "    \"sigSource\": \"" << e.sigSource << "\",\n"
        << "    \"sigPath\": \"" << e.sigPath << "\",\n"
        << "    \"verifiedBy\": \"" << e.verifiedBy << "\"\n"
        << "  }";
  }
  out << "\n}\n";
  apm::fs::writeFile(sigCachePath(), out.str(), true);
}

static apm::repo::DebSignaturePolicy getDebSigPolicy(const apm::repo::RepoIndexList &indices,
                                                     const apm::repo::PackageEntry &pkg) {
  for (const auto &idx : indices) {
    if (idx.source.uri == pkg.repoUri && idx.source.dist == pkg.repoDist) {
      return idx.source.debSignaturePolicy;
    }
  }
  return apm::repo::DebSignaturePolicy::Disabled;
}

static std::string makeSigLocalPath(const std::string &debPath, const char *ext) {
  return debPath + ext; // e.g. ".asc" or ".gpg"
}

static std::string makeSigUrl(const apm::repo::PackageEntry &pkg, const char *ext) {
  // If Filename is absolute URL, append ext; else compose from repoUri
  const std::string &fname = pkg.filename;
  if (startsWith(fname, "http://") || startsWith(fname, "https://")) {
    return fname + ext;
  }
  std::string base = pkg.repoUri;
  if (!base.empty() && base.back() == '/') base.pop_back();
  return base + "/" + fname + ext;
}

static bool ensureDebSignature(const apm::repo::PackageEntry &pkg,
                               const std::string &debPath,
                               std::string &sigPathOut,
                               std::string *errorMsg) {
  // Prefer .asc then .gpg
  std::string ascPath = makeSigLocalPath(debPath, ".asc");
  std::string gpgPath = makeSigLocalPath(debPath, ".gpg");
  if (apm::fs::pathExists(ascPath)) { sigPathOut = ascPath; return true; }
  if (apm::fs::pathExists(gpgPath)) { sigPathOut = gpgPath; return true; }

  // Try download .asc
  auto ascUrl = makeSigUrl(pkg, ".asc");
  std::string dlErr;
  if (apm::net::downloadFile(ascUrl, ascPath, &dlErr, nullptr)) {
    if (apm::fs::pathExists(ascPath)) { sigPathOut = ascPath; return true; }
  }
  // Fallback to .gpg
  auto gpgUrl = makeSigUrl(pkg, ".gpg");
  dlErr.clear();
  if (apm::net::downloadFile(gpgUrl, gpgPath, &dlErr, nullptr)) {
    if (apm::fs::pathExists(gpgPath)) { sigPathOut = gpgPath; return true; }
  }

  if (errorMsg) *errorMsg = "No detached signature available for .deb";
  return false;
}

static bool verifyDebGpg(const apm::repo::PackageEntry &pkg,
                         const std::string &debPath,
                         const std::string &sigPath,
                         std::string *errorMsg,
                         std::string *fingerprintOut = nullptr) {
  std::string err;
  if (!apm::crypto::verifyDetachedSignature(debPath, sigPath,
                                            apm::config::getTrustedKeysDir(),
                                            &err, fingerprintOut)) {
    if (errorMsg) *errorMsg = err.empty() ? "Signature verification failed" : err;
    apm::logger::error("verifyDebGpg: " + (errorMsg ? *errorMsg : std::string("failed")));
    return false;
  }
  apm::logger::info("verifyDebGpg: OK for " + pkg.packageName + " (" + debPath + ")");
  return true;
}

// Determine which architecture should be used for resolver/installer logic.
// Honor any explicit repo overrides, fall back to the global default otherwise.
static std::string determineRepoArch(const RepoIndexList &repoIndices) {
  std::string detected;

  for (const auto &idx : repoIndices) {
    if (idx.source.format == apm::repo::RepoFormat::App || idx.arch.empty())
      continue;

    if (detected.empty()) {
      detected = idx.arch;
      continue;
    }

    if (detected != idx.arch) {
      apm::logger::warn(
          "determineRepoArch: multiple repo architectures detected (" +
          detected + " vs " + idx.arch +
          "); falling back to default: " + apm::config::getDefaultArch());
      return apm::config::getDefaultArch();
    }
  }

  if (!detected.empty())
    return detected;

  return apm::config::getDefaultArch();
}

// Ensure we have a .deb for this package in PKGS_DIR.
// Uses proper repo mapping:
//   - If existing .deb in PKGS_DIR, use that
//   - Else if Filename is full URL, download from it
//   - Else if repoUri is set, download repoUri + "/" + Filename
//   - Else ask user to place .deb manually
static bool ensureDebForPackage(
    const PackageEntry &pkg, std::string &debPath, std::string *errorMsg,
    const InstallProgressCallback &progressCb,
    std::vector<apm::net::DownloadRequest> *pendingDownloads = nullptr) {
  std::string nameErr;
  if (!apm::security::validatePackageName(pkg.packageName, &nameErr)) {
    if (errorMsg)
      *errorMsg = nameErr;
    apm::logger::error("ensureDebForPackage: " + nameErr);
    return false;
  }

    if (!isSafeFilenameComponent(pkg.version, false) ||
      !isSafeFilenameComponent(pkg.architecture, true)) {
    if (errorMsg)
      *errorMsg = "Package version or architecture contains unsupported "
                  "filename characters";
    apm::logger::error("ensureDebForPackage: invalid package filename fields " +
                       pkg.packageName);
    return false;
  }

  std::string debName = makeDebFileName(pkg);
  debPath = apm::fs::joinPath(apm::config::getPkgsDir(), debName);

  // Ensure PKGS_DIR exists
  if (!apm::fs::createDirs(apm::config::getPkgsDir())) {
    if (errorMsg)
      *errorMsg = "Failed to create PKGS_DIR: " +
                  std::string(apm::config::getPkgsDir());
    apm::logger::error("ensureDebForPackage: cannot create PKGS_DIR");
    return false;
  }

  // If it's already present locally, we are done.
  if (apm::fs::pathExists(debPath)) {
    apm::logger::info("ensureDebForPackage: using existing local .deb: " +
                      debPath);
    return true;
  }

  if (pkg.filename.empty()) {
    std::string msg = "Package " + pkg.packageName +
                      " has no Filename field; please place .deb at " + debPath;
    if (errorMsg)
      *errorMsg = msg;
    apm::logger::warn("ensureDebForPackage: " + msg);
    return false;
  }

  // If user manually dropped a file with the filename basename, use it.
  std::string fname = pkg.filename;
  auto slashPos = fname.find_last_of('/');
  if (slashPos != std::string::npos) {
    fname = fname.substr(slashPos + 1);
  }

  std::string altLocalPath =
      apm::fs::joinPath(apm::config::getPkgsDir(), fname);
  if (apm::fs::pathExists(altLocalPath)) {
    debPath = altLocalPath;
    apm::logger::info("ensureDebForPackage: using local .deb: " + debPath);
    return true;
  }

  // Build URL
  std::string url;
  if (startsWith(pkg.filename, "http://") ||
      startsWith(pkg.filename, "https://")) {
    url = pkg.filename;
  } else if (!pkg.repoUri.empty()) {
    url = pkg.repoUri;
    if (!url.empty() && url.back() != '/') {
      url.push_back('/');
    }
    url += pkg.filename;
  } else {
    std::string msg = "Cannot construct download URL for package " +
                      pkg.packageName + "; Filename=" + pkg.filename +
                      ", repoUri is empty. Place the .deb manually at " +
                      debPath;
    if (errorMsg)
      *errorMsg = msg;
    apm::logger::warn("ensureDebForPackage: " + msg);
    return false;
  }

  apm::logger::info("ensureDebForPackage: downloading " + url + " -> " +
                    debPath);

  apm::net::TransferProgressCallback downloadProgress;
  if (progressCb) {
    const std::string pkgName = pkg.packageName;
    downloadProgress = [progressCb,
                        pkgName](const apm::net::TransferProgress &tp) {
      InstallProgress prog;
      prog.event = InstallProgressEvent::Download;
      prog.packageName = pkgName;
      prog.url = tp.url;
      prog.destination = tp.destination;
      prog.downloadedBytes = tp.downloadedBytes;
      prog.totalBytes = tp.downloadTotal;
      prog.uploadedBytes = tp.uploadedBytes;
      prog.uploadTotal = tp.uploadTotal;
      prog.downloadSpeedBytesPerSec = tp.downloadSpeedBytesPerSec;
      prog.uploadSpeedBytesPerSec = tp.uploadSpeedBytesPerSec;
      prog.finished = tp.finished;
      progressCb(prog);
    };
  }

  if (pendingDownloads) {
    apm::net::DownloadRequest req;
    req.url = url;
    req.destination = debPath;
    req.progressCb = downloadProgress;
    pendingDownloads->push_back(std::move(req));
    return true;
  }

  std::string dlErr;
  if (!apm::net::downloadFile(url, debPath, &dlErr, downloadProgress)) {
    std::string msg = "Download failed for " + url + ": " + dlErr;
    if (errorMsg)
      *errorMsg = msg;
    apm::logger::error("ensureDebForPackage: " + msg);
    return false;
  }

  return true;
}

// Recursively delete a directory tree (best-effort)
static void removeDirRecursive(const std::string &path) {
  DIR *dir = ::opendir(path.c_str());
  if (!dir) {
    ::unlink(path.c_str());
    return;
  }

  struct dirent *ent;
  while ((ent = ::readdir(dir)) != nullptr) {
    std::string name = ent->d_name;
    if (name == "." || name == "..")
      continue;

    std::string child = apm::fs::joinPath(path, name);

    struct stat st{};
    if (::lstat(child.c_str(), &st) != 0) {
      continue;
    }

    if (S_ISDIR(st.st_mode)) {
      removeDirRecursive(child);
      ::rmdir(child.c_str());
    } else {
      ::unlink(child.c_str());
    }
  }

  ::closedir(dir);
  ::rmdir(path.c_str());
}

static bool ensureTermuxRuntimeDirs() {
  bool ok = true;
  auto mk = [&](const std::string &path) {
    ok = ensureDirectoryMode(path, 0755) && ok;
  };

  mk(apm::config::getTermuxRoot());
  mk(apm::config::getTermuxPrefix());
  mk(apm::config::getTermuxInstalledDir());

  static const char *kRootSubdirs[] = {"bin", "lib", "lib64", "lib32", "opt",
                                       "mnt", "var", "etc",   "tmp",   "home"};
  for (const auto *dir : kRootSubdirs) {
    mk(apm::fs::joinPath(apm::config::getTermuxRoot(), dir));
  }

  static const char *kPrefixSubdirs[] = {"bin",     "lib",     "lib64", "lib32",
                                         "libexec", "include", "share", "etc",
                                         "opt",     "var",     "tmp"};
  for (const auto *dir : kPrefixSubdirs) {
    mk(apm::fs::joinPath(apm::config::getTermuxPrefix(), dir));
  }

  mk(apm::config::getApmBinDir());
  return ok;
}

static bool copyFilePreserveMode(const std::string &src,
                                 const std::string &dst) {
  int inFd = ::open(src.c_str(), O_RDONLY | O_CLOEXEC);
  if (inFd < 0) {
    apm::logger::warn("install_manager: cannot open source file " + src +
                      ": " + std::strerror(errno));
    return false;
  }

  struct stat st{};
  if (::fstat(inFd, &st) != 0) {
    apm::logger::warn("install_manager: cannot stat source file " + src +
                      ": " + std::strerror(errno));
    ::close(inFd);
    return false;
  }

  auto pos = dst.find_last_of('/');
  if (pos != std::string::npos) {
    std::string parent = dst.substr(0, pos);
    if (!parent.empty() && !apm::fs::createDirs(parent)) {
      apm::logger::warn("install_manager: cannot create destination parent " +
                        parent);
      ::close(inFd);
      return false;
    }
  }

  ::unlink(dst.c_str());

  const mode_t mode = st.st_mode & 07777;
  std::string rewrittenScript;
  const bool useRewrittenScript =
      rewriteLegacyTermuxScriptContent(src, st, rewrittenScript);
  int outFd = ::open(dst.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
                     mode);
  if (outFd < 0) {
    apm::logger::warn("install_manager: cannot open destination file " + dst +
                      ": " + std::strerror(errno));
    ::close(inFd);
    return false;
  }

  if (useRewrittenScript) {
    const char *data = rewrittenScript.data();
    ssize_t remaining = static_cast<ssize_t>(rewrittenScript.size());
    while (remaining > 0) {
      ssize_t w = ::write(outFd, data, static_cast<std::size_t>(remaining));
      if (w < 0) {
        if (errno == EINTR) {
          continue;
        }
        apm::logger::warn("install_manager: failed to write rewritten script " +
                          dst + ": " + std::strerror(errno));
        ::close(inFd);
        ::close(outFd);
        ::unlink(dst.c_str());
        return false;
      }
      if (w == 0) {
        apm::logger::warn("install_manager: zero-byte write while rewriting " +
                          src + " -> " + dst);
        ::close(inFd);
        ::close(outFd);
        ::unlink(dst.c_str());
        return false;
      }
      data += w;
      remaining -= w;
    }
  } else {
    char buffer[65536];
    while (true) {
      ssize_t n = ::read(inFd, buffer, sizeof(buffer));
      if (n < 0) {
        if (errno == EINTR) {
          continue;
        }
        apm::logger::warn("install_manager: failed to read file " + src + ": " +
                          std::strerror(errno));
        ::close(inFd);
        ::close(outFd);
        ::unlink(dst.c_str());
        return false;
      }
      if (n == 0) {
        break;
      }

      ssize_t written = 0;
      while (written < n) {
        ssize_t w = ::write(outFd, buffer + written,
                            static_cast<std::size_t>(n - written));
        if (w < 0) {
          if (errno == EINTR) {
            continue;
          }
          apm::logger::warn("install_manager: failed to write file " + dst +
                            ": " + std::strerror(errno));
          ::close(inFd);
          ::close(outFd);
          ::unlink(dst.c_str());
          return false;
        }
        if (w == 0) {
          apm::logger::warn("install_manager: zero-byte write while copying " +
                            src + " -> " + dst);
          ::close(inFd);
          ::close(outFd);
          ::unlink(dst.c_str());
          return false;
        }
        written += w;
      }
    }
  }

  bool ok = true;
  const auto &ctx = shellAccessContext();
  if (ctx.haveShellGid && ::fchown(outFd, 0, ctx.shellGid) != 0) {
    apm::logger::warn("install_manager: chown failed for " + dst + ": " +
                      std::strerror(errno));
    ok = false;
  }

  if (::fchmod(outFd, shellReadableMode(mode, false)) != 0) {
    apm::logger::warn("install_manager: chmod failed for " + dst + ": " +
                      std::strerror(errno));
    ok = false;
  }

  if (::close(outFd) != 0) {
    apm::logger::warn("install_manager: close failed for " + dst + ": " +
                      std::strerror(errno));
    ok = false;
  }
  ::close(inFd);
  if (!ok) {
    ::unlink(dst.c_str());
  }
  return ok;
}

static bool copySymlink(const std::string &src, const std::string &dst) {
  std::vector<char> buf(4096, 0);
  ssize_t len = ::readlink(src.c_str(), buf.data(), buf.size() - 1);
  if (len < 0) {
    apm::logger::warn("install_manager: readlink failed for " + src);
    return false;
  }
  buf[static_cast<std::size_t>(len)] = '\0';

  std::string target(buf.data());
  if (!target.empty() && target.front() == '/') {
    if (!hasPathPrefixBoundary(target, kLegacyTermuxPrefix)) {
      apm::logger::warn("install_manager: unsafe Termux symlink target " +
                        target + " from " + src);
      return false;
    }

    target = apm::config::getTermuxPrefix() +
             target.substr(std::strlen(kLegacyTermuxPrefix));
  }

  auto pos = dst.find_last_of('/');
  if (pos != std::string::npos) {
    std::string parent = dst.substr(0, pos);
    if (!parent.empty()) {
      apm::fs::createDirs(parent);
    }
  }

  ::unlink(dst.c_str());
  if (::symlink(target.c_str(), dst.c_str()) != 0) {
    apm::logger::warn("install_manager: symlink failed for " + dst);
    return false;
  }

  auto slash = dst.find_last_of('/');
  if (slash != std::string::npos) {
    std::string parent = dst.substr(0, slash);
    if (!parent.empty()) {
      normalizeShellReadablePath(parent);
    }
  }

  return true;
}

static bool copyTermuxTree(const std::string &srcDir, const std::string &dstDir,
                           const std::string &relativeBase,
                           std::vector<std::string> &installedPaths) {
  if (!ensureDirectoryMode(dstDir, 0755)) {
    apm::logger::warn("install_manager: failed to create Termux dest " +
                      dstDir);
    return false;
  }

  DIR *dir = ::opendir(srcDir.c_str());
  if (!dir) {
    apm::logger::warn("install_manager: cannot open Termux source " + srcDir);
    return false;
  }

  struct dirent *ent;
  while ((ent = ::readdir(dir)) != nullptr) {
    std::string name = ent->d_name;
    if (name == "." || name == "..")
      continue;

    std::string srcPath = apm::fs::joinPath(srcDir, name);
    std::string dstPath = apm::fs::joinPath(dstDir, name);
    std::string relPath =
        relativeBase.empty() ? name : relativeBase + "/" + name;

    struct stat st{};
    if (::lstat(srcPath.c_str(), &st) != 0) {
      continue;
    }

    if (S_ISDIR(st.st_mode)) {
      if (!copyTermuxTree(srcPath, dstPath, relPath, installedPaths)) {
        ::closedir(dir);
        return false;
      }
      if (!ensureDirectoryMode(dstPath, st.st_mode & 07777)) {
        ::closedir(dir);
        return false;
      }
      continue;
    }

    bool ok = false;
    if (S_ISLNK(st.st_mode)) {
      ok = copySymlink(srcPath, dstPath);
    } else {
      ok = copyFilePreserveMode(srcPath, dstPath);
    }

    if (!ok) {
      ::closedir(dir);
      return false;
    }

    installedPaths.push_back(relPath);
  }

  ::closedir(dir);
  return true;
}

static bool writeTermuxManifest(const std::string &installRoot,
                                const std::vector<std::string> &paths) {
  std::ostringstream ss;
  for (const auto &p : paths) {
    ss << p << "\n";
  }
  const std::string manifestPath = apm::fs::joinPath(installRoot, "files.list");
  if (!apm::fs::writeFile(manifestPath, ss.str(), true)) {
    return false;
  }
  normalizeShellReadablePath(installRoot);
  normalizeShellReadablePath(manifestPath);
  return true;
}

static bool readTermuxManifest(const std::string &installRoot,
                               std::vector<std::string> &paths) {
  std::string content;
  if (!apm::fs::readFile(apm::fs::joinPath(installRoot, "files.list"),
                         content)) {
    return false;
  }

  std::istringstream in(content);
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (line.empty())
      continue;
    paths.push_back(line);
  }
  return true;
}

static bool createTermuxWrapper(const std::string &commandName) {
  if (commandName.empty())
    return false;

  if (!apm::fs::createDirs(apm::config::getApmBinDir())) {
    apm::logger::warn("install_manager: failed to create wrapper dir");
    return false;
  }

  std::string target =
      apm::fs::joinPath(apm::config::getApmBinDir(), commandName);
  std::ostringstream script;
  script << "#!/system/bin/sh\n";
  script << ". " << apm::config::getTermuxEnvFile() << "\n";
  script << "exec " << apm::config::getTermuxPrefix() << "/bin/" << commandName
         << " \"$@\"\n";

  if (!apm::fs::writeFile(target, script.str())) {
    apm::logger::warn("install_manager: failed to write wrapper " + target);
    return false;
  }

  if (::chmod(target.c_str(), 0755) != 0) {
    apm::logger::warn("install_manager: chmod failed for wrapper " + target);
  }
  normalizeShellReadablePath(target);

  return true;
}

static bool removeTermuxWrapper(const std::string &commandName) {
  if (commandName.empty())
    return true;
  std::string target =
      apm::fs::joinPath(apm::config::getApmBinDir(), commandName);
  return apm::fs::removeFile(target);
}

static bool pruneEmptyDirs(const std::string &root, bool keepRoot);

static bool removeInstalledTermuxPaths(const std::vector<std::string> &paths,
                                       std::string *errorMsg = nullptr) {
  bool ok = true;

  for (const auto &rel : paths) {
    std::string full = apm::fs::joinPath(apm::config::getTermuxRoot(), rel);
    if (!apm::fs::removeFile(full) && apm::fs::pathExists(full)) {
      ok = false;
      if (errorMsg && errorMsg->empty()) {
        *errorMsg = "Failed to remove Termux payload path: " + full;
      }
    }

    static const std::string kBinPrefix = "usr/bin/";
    if (rel.compare(0, kBinPrefix.size(), kBinPrefix) == 0) {
      std::string cmd = rel.substr(kBinPrefix.size());
      auto slash = cmd.find('/');
      if (slash == std::string::npos && !cmd.empty()) {
        if (!removeTermuxWrapper(cmd)) {
          ok = false;
          if (errorMsg && errorMsg->empty()) {
            *errorMsg = "Failed to remove Termux wrapper: " + cmd;
          }
        }
      }
    }
  }

  return ok;
}

static void rollbackTermuxInstall(
    const std::string &installRoot,
    const std::vector<std::string> &installedPaths) {
  removeInstalledTermuxPaths(installedPaths);
  pruneEmptyDirs(apm::fs::joinPath(apm::config::getTermuxRoot(), "usr"), true);
  apm::fs::removeDirRecursive(installRoot);
}

static bool detectTermuxLayout(const std::string &dataDir) {
  std::string termuxUsr =
      apm::fs::joinPath(dataDir, "data/data/com.termux/files/usr");
  return apm::fs::isDirectory(termuxUsr);
}

static bool isEffectivelyEmptyDirectory(const std::string &path) {
  return apm::fs::isDirectory(path) && apm::fs::listDir(path, true).empty();
}

static bool rewriteTermuxPathsDuringExtraction(
    const std::string &dataDir, const std::string &installRoot,
    std::vector<std::string> &installedPaths, std::string *errorMsg) {
  installedPaths.clear();

  std::string termuxUsr =
      apm::fs::joinPath(dataDir, "data/data/com.termux/files/usr");
  if (!apm::fs::isDirectory(termuxUsr)) {
    if (errorMsg) {
      *errorMsg = "Termux layout not found in package payload";
    }
    return false;
  }

  std::string envErr;
  if (!ensureTermuxRuntimeDirs() ||
      !apm::daemon::path::ensureTermuxEnvFile(&envErr)) {
    if (errorMsg)
      *errorMsg = envErr.empty() ? "Failed to prepare Termux runtime directories"
                                 : envErr;
    return false;
  }

  apm::fs::removeDirRecursive(installRoot);
  if (!apm::fs::createDirs(installRoot)) {
    if (errorMsg)
      *errorMsg = "Failed to prepare Termux install root: " + installRoot;
    return false;
  }

  if (!copyTermuxTree(termuxUsr, apm::config::getTermuxPrefix(), "usr",
                      installedPaths)) {
    if (errorMsg)
      *errorMsg = "Failed to rewrite Termux paths during extraction";
    rollbackTermuxInstall(installRoot, installedPaths);
    return false;
  }

  if (!writeTermuxManifest(installRoot, installedPaths)) {
    if (errorMsg)
      *errorMsg = "Failed to write Termux manifest";
    rollbackTermuxInstall(installRoot, installedPaths);
    return false;
  }

  return true;
}

static bool pruneEmptyDirs(const std::string &root, bool keepRoot = true) {
  DIR *dir = ::opendir(root.c_str());
  if (!dir) {
    return false;
  }

  bool empty = true;
  struct dirent *ent;
  while ((ent = ::readdir(dir)) != nullptr) {
    std::string name = ent->d_name;
    if (name == "." || name == "..")
      continue;

    std::string child = apm::fs::joinPath(root, name);
    struct stat st{};
    if (::lstat(child.c_str(), &st) != 0) {
      continue;
    }

    if (S_ISDIR(st.st_mode)) {
      bool childEmpty = pruneEmptyDirs(child, false);
      if (!childEmpty) {
        empty = false;
      }
    } else {
      empty = false;
    }
  }

  ::closedir(dir);

  if (empty && !keepRoot) {
    ::rmdir(root.c_str());
  }

  return empty;
}

static bool removeTermuxPackageFiles(const apm::status::InstalledPackage &ip,
                                     std::string *errorMsg) {
  std::vector<std::string> manifest;
  if (!readTermuxManifest(ip.installRoot, manifest)) {
    if (errorMsg) {
      *errorMsg = "Missing Termux package manifest at " + ip.installRoot;
    }
    apm::logger::error("removeTermuxPackageFiles: missing manifest at " +
                       ip.installRoot);
    return false;
  }

  std::string removeErr;
  bool ok = removeInstalledTermuxPaths(manifest, &removeErr);
  pruneEmptyDirs(apm::fs::joinPath(apm::config::getTermuxRoot(), "usr"), true);
  if (!apm::fs::removeDirRecursive(ip.installRoot)) {
    ok = false;
    if (removeErr.empty()) {
      removeErr = "Failed to remove Termux install metadata: " + ip.installRoot;
    }
  }

  if (!ok && errorMsg) {
    *errorMsg = removeErr.empty() ? "Failed to remove Termux package payload"
                                  : removeErr;
  }
  return ok;
}

static bool removeNonTermuxPackageTree(const std::string &installRoot,
                                       std::string *errorMsg) {
  if (installRoot.empty()) {
    if (errorMsg) {
      *errorMsg = "Install root is empty";
    }
    return false;
  }

  if (!apm::fs::pathExists(installRoot)) {
    apm::logger::warn("removePackage: installRoot does not exist: " +
                      installRoot);
    return true;
  }

  if (apm::fs::removeDirRecursive(installRoot) &&
      !apm::fs::pathExists(installRoot)) {
    return true;
  }

  if (errorMsg) {
    *errorMsg = "Failed to remove install root: " + installRoot;
  }
  return false;
}

static bool removePackagePayload(const apm::status::InstalledPackage &ip,
                                 std::string *errorMsg) {
  if (ip.termuxPackage) {
    return removeTermuxPackageFiles(ip, errorMsg);
  }

  return removeNonTermuxPackageTree(ip.installRoot, errorMsg);
}

static bool cleanupStaleTermuxInstallRoot(const std::string &packageName,
                                          const std::string &installRoot,
                                          std::string *errorMsg) {
  apm::status::InstalledDb installedDb;
  std::string dbErr;
  if (!apm::status::loadStatus(installedDb, &dbErr)) {
    if (errorMsg) {
      *errorMsg = dbErr.empty() ? "Failed to inspect installed package status"
                                : dbErr;
    }
    apm::logger::warn("install_manager: cannot inspect status DB while "
                      "checking stale Termux install root for " +
                      packageName + ": " + dbErr);
    return false;
  }

  auto it = installedDb.find(packageName);
  if (it != installedDb.end() && it->second.termuxPackage) {
    return false;
  }

  std::vector<std::string> manifest;
  if (!readTermuxManifest(installRoot, manifest)) {
    apm::logger::warn("install_manager: stale Termux install root missing "
                      "manifest: " + installRoot);
  }

  apm::logger::warn("install_manager: removing stale Termux install root " +
                    installRoot + " for " + packageName);
  rollbackTermuxInstall(installRoot, manifest);

  if (apm::fs::pathExists(installRoot)) {
    if (errorMsg) {
      *errorMsg = "Failed to remove stale Termux install root: " + installRoot;
    }
    return false;
  }
  return true;
}

// Install a single package from a .deb into INSTALLED_DIR.
static bool installSinglePackage(const PackageEntry &pkg,
                                 const std::string &debPath,
                                 const InstallOptions &opts,
                                 const std::string &installRoot,
                                 std::string *errorMsg) {
  std::string nameErr;
  if (!apm::security::validatePackageName(pkg.packageName, &nameErr)) {
    if (errorMsg)
      *errorMsg = nameErr;
    apm::logger::error("installSinglePackage: " + nameErr);
    return false;
  }

  apm::logger::info("installSinglePackage: installing " + pkg.packageName +
                    " from " + debPath);

  const std::string cacheDir = apm::config::getCacheDir();
  if (!apm::fs::createDirs(cacheDir)) {
    if (errorMsg)
      *errorMsg = "Failed to create package cache directory: " + cacheDir;
    apm::logger::error("installSinglePackage: cannot create " + cacheDir);
    return false;
  }

  std::string tmpPattern =
      apm::fs::joinPath(cacheDir, "apm-install-" + pkg.packageName + "-XXXXXX");
  std::vector<char> tmpPatternBytes(tmpPattern.begin(), tmpPattern.end());
  tmpPatternBytes.push_back('\0');
  char *createdTmpRoot = ::mkdtemp(tmpPatternBytes.data());
  if (!createdTmpRoot) {
    if (errorMsg)
      *errorMsg = "Failed to create package temp directory: " +
                  std::string(std::strerror(errno));
    apm::logger::error("installSinglePackage: cannot create package temp "
                       "directory");
    return false;
  }
  const std::string tmpRoot(createdTmpRoot);

  std::string workDir = apm::fs::joinPath(tmpRoot, "work");
  if (!apm::fs::createDirs(workDir)) {
    if (errorMsg)
      *errorMsg = "Failed to create work directory: " + workDir;
    apm::logger::error("installSinglePackage: cannot create " + workDir);
    removeDirRecursive(tmpRoot);
    return false;
  }

  // Extract .deb
  apm::deb::DebParts parts;
  std::string err;
  if (!apm::deb::extractDebArchive(debPath, workDir, parts, &err)) {
    if (errorMsg)
      *errorMsg = "extractDebArchive failed: " + err;
    apm::logger::error("installSinglePackage: extractDebArchive failed: " +
                       err);
    removeDirRecursive(tmpRoot);
    return false;
  }

  // Extract control and data tars
  std::string controlDir = apm::fs::joinPath(workDir, "control");
  std::string dataDir = apm::fs::joinPath(workDir, "data");

  if (!apm::fs::createDirs(controlDir) || !apm::fs::createDirs(dataDir)) {
    if (errorMsg)
      *errorMsg = "Failed to create control/data dirs in " + workDir;
    apm::logger::error("installSinglePackage: cannot create control/data dirs");
    removeDirRecursive(tmpRoot);
    return false;
  }

  if (!parts.controlTarPath.empty()) {
    if (!apm::tar::extractTar(parts.controlTarPath, controlDir, &err)) {
      if (errorMsg)
        *errorMsg = "Failed to extract control tar: " + err;
      apm::logger::error("installSinglePackage: control tar extract failed: " +
                         err);
      removeDirRecursive(tmpRoot);
      return false;
    }
  }

  if (!parts.dataTarPath.empty()) {
    bool dataExtracted = false;
    if (opts.isTermuxPackage) {
      apm::tar::ExtractOptions tarOptions;
      tarOptions.allowedAbsoluteSymlinkTargetPrefixes.push_back(
          kLegacyTermuxPrefix);
      dataExtracted =
          apm::tar::extractTar(parts.dataTarPath, dataDir, tarOptions, &err);
    } else {
      dataExtracted = apm::tar::extractTar(parts.dataTarPath, dataDir, &err);
    }

    if (!dataExtracted) {
      if (errorMsg)
        *errorMsg = "Failed to extract data tar: " + err;
      apm::logger::error("installSinglePackage: data tar extract failed: " +
                         err);
      removeDirRecursive(tmpRoot);
      return false;
    }
  }

  // Parse control file (sanity check, non-fatal)
  std::string controlPath = apm::fs::joinPath(controlDir, "control");
  auto cf = apm::control::parseControlFile(controlPath);
  if (!cf.packageName.empty() && cf.packageName != pkg.packageName) {
    apm::logger::warn("installSinglePackage: control file package name (" +
                      cf.packageName + ") != repo package name (" +
                      pkg.packageName + ")");
  }

  if (!apm::fs::createDirs(apm::config::getInstalledDir())) {
    if (errorMsg)
      *errorMsg = "Failed to create INSTALLED_DIR: " +
                  std::string(apm::config::getInstalledDir());
    apm::logger::error("installSinglePackage: cannot create INSTALLED_DIR");
    removeDirRecursive(tmpRoot);
    return false;
  }

  auto lastSlash = installRoot.find_last_of('/');
  if (lastSlash != std::string::npos) {
    std::string parent = installRoot.substr(0, lastSlash);
    if (!apm::fs::createDirs(parent)) {
      if (errorMsg)
        *errorMsg = "Failed to create install parent: " + parent;
      apm::logger::error("installSinglePackage: cannot create parent dir: " +
                         parent);
      removeDirRecursive(tmpRoot);
      return false;
    }
  }

  const bool termuxLayout = detectTermuxLayout(dataDir);
  const bool termuxMode = opts.isTermuxPackage || termuxLayout;

  if (apm::fs::pathExists(installRoot)) {
    if (!opts.reinstall) {
      bool cleanedStaleRoot = false;
      if (termuxMode) {
        cleanedStaleRoot = cleanupStaleTermuxInstallRoot(
            pkg.packageName, installRoot, errorMsg);
      }

      if (!cleanedStaleRoot && apm::fs::pathExists(installRoot)) {
        if (errorMsg && errorMsg->empty())
          *errorMsg = "Install root already exists: " + installRoot;
        apm::logger::error("installSinglePackage: install root exists: " +
                           installRoot);
        removeDirRecursive(tmpRoot);
        return false;
      }
    }
    if (opts.reinstall && apm::fs::pathExists(installRoot)) {
      apm::fs::removeDirRecursive(installRoot);
    }
  }

  if (termuxMode) {
    if (!termuxLayout) {
      if (isEffectivelyEmptyDirectory(dataDir)) {
        if (!ensureDirectoryMode(installRoot, 0755)) {
          if (errorMsg)
            *errorMsg = "Failed to prepare Termux install root: " + installRoot;
          apm::logger::error("installSinglePackage: cannot create Termux "
                             "metadata-only install root: " +
                             installRoot);
          removeDirRecursive(tmpRoot);
          return false;
        }

        std::vector<std::string> installedPaths;
        if (!writeTermuxManifest(installRoot, installedPaths)) {
          if (errorMsg)
            *errorMsg = "Failed to write Termux manifest";
          apm::fs::removeDirRecursive(installRoot);
          removeDirRecursive(tmpRoot);
          return false;
        }

        removeDirRecursive(tmpRoot);
        apm::logger::info("installSinglePackage: installed metadata-only "
                          "Termux package " +
                          pkg.packageName);
        return true;
      }

      if (errorMsg)
        *errorMsg = "Termux package flag set but layout not detected";
      apm::logger::error(
          "installSinglePackage: Termux flag set but no Termux layout found");
      removeDirRecursive(tmpRoot);
      return false;
    }

    std::vector<std::string> installedPaths;
    if (!rewriteTermuxPathsDuringExtraction(dataDir, installRoot,
                                            installedPaths, errorMsg)) {
      if (errorMsg && errorMsg->empty()) {
        *errorMsg = "Failed to install Termux payload";
      }
      removeDirRecursive(tmpRoot);
      return false;
    }

    for (const auto &rel : installedPaths) {
      static const std::string kBinPrefix = "usr/bin/";
      if (rel.compare(0, kBinPrefix.size(), kBinPrefix) != 0) {
        continue;
      }
      std::string cmd = rel.substr(kBinPrefix.size());
      auto slashPos = cmd.find('/');
      if (slashPos != std::string::npos || cmd.empty())
        continue;
      createTermuxWrapper(cmd);
    }

    removeDirRecursive(tmpRoot);
    apm::logger::info("installSinglePackage: installed Termux payload for " +
                      pkg.packageName + " into " +
                      std::string(apm::config::getTermuxPrefix()));
    return true;
  }

  if (::rename(dataDir.c_str(), installRoot.c_str()) < 0) {
    std::string msg = "Failed to move data dir " + dataDir + " -> " +
                      installRoot + ": " + std::strerror(errno);
    if (errorMsg)
      *errorMsg = msg;
    apm::logger::error("installSinglePackage: " + msg);
    removeDirRecursive(tmpRoot);
    return false;
  }

  removeDirRecursive(tmpRoot);

  apm::logger::info("installSinglePackage: installed " + pkg.packageName +
                    " to " + installRoot);
  return true;
}

// Compare version strings in a natural-ish way (digits vs digits, text vs
// text). Not a full dpkg implementation, but good enough for most SemVer-ish
// versions.
static int compareVersionSimple(const std::string &a, const std::string &b) {
  std::size_t i = 0, j = 0;
  const std::size_t na = a.size();
  const std::size_t nb = b.size();

  while (i < na || j < nb) {
    // If one string ended, shorter is "smaller"
    if (i >= na)
      return -1;
    if (j >= nb)
      return 1;

    // Decide chunk type
    bool aIsDigit = std::isdigit(static_cast<unsigned char>(a[i])) != 0;
    bool bIsDigit = std::isdigit(static_cast<unsigned char>(b[j])) != 0;

    // Extract chunk from a
    std::size_t iStart = i;
    while (i < na &&
           (std::isdigit(static_cast<unsigned char>(a[i])) != 0) == aIsDigit) {
      ++i;
    }
    std::string aChunk = a.substr(iStart, i - iStart);

    // Extract chunk from b
    std::size_t jStart = j;
    while (j < nb &&
           (std::isdigit(static_cast<unsigned char>(b[j])) != 0) == bIsDigit) {
      ++j;
    }
    std::string bChunk = b.substr(jStart, j - jStart);

    if (aIsDigit && bIsDigit) {
      // Strip leading zeros
      auto stripZeros = [](const std::string &s) -> std::string {
        std::size_t pos = 0;
        while (pos < s.size() && s[pos] == '0')
          ++pos;
        std::string out = s.substr(pos);
        return out.empty() ? "0" : out;
      };

      std::string an = stripZeros(aChunk);
      std::string bn = stripZeros(bChunk);

      if (an.size() < bn.size())
        return -1;
      if (an.size() > bn.size())
        return 1;
      int cmp = an.compare(bn);
      if (cmp != 0)
        return (cmp < 0) ? -1 : 1;
    } else if (aIsDigit != bIsDigit) {
      // Arbitrary but stable: treat digit run > non-digit
      return aIsDigit ? 1 : -1;
    } else {
      int cmp = aChunk.compare(bChunk);
      if (cmp != 0)
        return (cmp < 0) ? -1 : 1;
    }
  }

  return 0;
}

// ---------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------

// Resolve dependencies, download payloads, and apply packages in order. The
// optional progress callback receives download bytes as we fetch artifacts.
bool installWithDeps(const RepoIndexList &repoIndices,
                     const std::string &rootPackage, const InstallOptions &opts,
                     InstallResult &result,
                     InstallProgressCallback progressCb) {
  result = InstallResult{};

  if (rootPackage.empty()) {
    result.ok = false;
    result.message = "Root package name is empty";
    apm::logger::error("installWithDeps: root package is empty");
    return false;
  }

  std::string rootNameErr;
  if (!apm::security::validatePackageName(rootPackage, &rootNameErr)) {
    result.ok = false;
    result.message = rootNameErr;
    apm::logger::error("installWithDeps: " + result.message);
    return false;
  }

  const std::string arch = determineRepoArch(repoIndices);

  // Merge all repo indices into a single PackageList view for the resolver.
  PackageList repoPkgs;
  std::size_t totalPkgs = 0;
  for (const auto &idx : repoIndices) {
    totalPkgs += idx.packages.size();
  }
  repoPkgs.reserve(totalPkgs);

  for (const auto &idx : repoIndices) {
    if (idx.source.format == apm::repo::RepoFormat::App)
      continue;
    bool idxTermux = idx.source.isTermuxRepo ||
                     idx.source.format == apm::repo::RepoFormat::Termux;
    for (const auto &pkg : idx.packages) {
      PackageEntry copy = pkg;
      if (idxTermux) {
        copy.isTermuxPackage = true;
      }
      repoPkgs.push_back(copy);
    }
  }

  int rootDebIndex = -1;
  int rootTermuxIndex = -1;
  for (std::size_t i = 0; i < repoPkgs.size(); ++i) {
    if (repoPkgs[i].packageName != rootPackage)
      continue;
    if (repoPkgs[i].isTermuxPackage) {
      if (rootTermuxIndex < 0)
        rootTermuxIndex = static_cast<int>(i);
    } else {
      if (rootDebIndex < 0)
        rootDebIndex = static_cast<int>(i);
    }
  }

  const apm::repo::PackageEntry *rootDeb =
      (rootDebIndex >= 0) ? &repoPkgs[static_cast<std::size_t>(rootDebIndex)]
                          : nullptr;
  const apm::repo::PackageEntry *rootTermux =
      (rootTermuxIndex >= 0)
          ? &repoPkgs[static_cast<std::size_t>(rootTermuxIndex)]
          : nullptr;

  bool termuxMode = opts.isTermuxPackage;
  if (!termuxMode && rootTermux && !rootDeb) {
    termuxMode = true;
  }

  if (!(termuxMode ? rootTermux : rootDeb)) {
    result.ok = false;
    result.message = "Package not found in " +
                     std::string(termuxMode ? "Termux" : "Debian") +
                     " repositories: " + rootPackage;
    apm::logger::error("installWithDeps: " + result.message);
    return false;
  }

  PackageList resolverPkgs;
  resolverPkgs.reserve(repoPkgs.size());
  for (const auto &pkg : repoPkgs) {
    if (termuxMode) {
      if (pkg.isTermuxPackage)
        resolverPkgs.push_back(pkg);
    } else {
      if (!pkg.isTermuxPackage)
        resolverPkgs.push_back(pkg);
    }
  }

  // Load current installed DB and prepare alreadyInstalled list for resolver.
  apm::status::InstalledDb installedDb;
  std::string dbErr;
  if (!apm::status::loadStatus(installedDb, &dbErr)) {
    result.ok = false;
    result.message = "Failed to load status DB: " + dbErr;
    apm::logger::error("installWithDeps: " + result.message);
    return false;
  }

  std::vector<std::string> alreadyInstalled;
  alreadyInstalled.reserve(installedDb.size());
  for (const auto &kv : installedDb) {
    if (kv.second.termuxPackage == termuxMode) {
      alreadyInstalled.push_back(kv.first);
    }
  }

  apm::dep::ResolutionResult res;
  std::string err;

  InstallOptions effectiveOpts = opts;
  effectiveOpts.isTermuxPackage = termuxMode;

  if (termuxMode) {
    if (!apm::dep::resolveTermuxDependencies(resolverPkgs, rootPackage, res,
                                             alreadyInstalled, &err)) {
      result.ok = false;
      result.message = "Dependency resolution failed: " + err;
      apm::logger::error("installWithDeps: " + result.message);
      return false;
    }
  } else {
    if (!apm::dep::resolveDependencies(resolverPkgs, rootPackage, arch, res,
                                       alreadyInstalled, &err)) {
      result.ok = false;
      result.message = "Dependency resolution failed: " + err;
      apm::logger::error("installWithDeps: " + result.message);
      return false;
    }
  }

  if (opts.simulate) {
    for (const auto *pkg : res.installOrder) {
      if (!pkg)
        continue;
      result.installedPackages.push_back(pkg->packageName);
    }

    std::ostringstream ss;
    ss << "Simulated install of " << rootPackage << ". Plan:";
    if (result.installedPackages.empty()) {
      ss << " (nothing)";
    } else {
      for (const auto &name : result.installedPackages) {
        ss << " " << name;
      }
    }
    result.ok = true;
    result.message = ss.str();
    apm::logger::info("installWithDeps (simulate): " + result.message);
    return true;
  }

  // Real install
  struct PlannedInstall {
    const PackageEntry *pkg = nullptr;
    std::string debPath;
  };

  std::vector<PlannedInstall> plannedInstalls;
  plannedInstalls.reserve(res.installOrder.size());
  std::vector<apm::net::DownloadRequest> downloadQueue;
  std::vector<std::string> downloadPkgNames;

  for (const auto *pkg : res.installOrder) {
    if (!pkg)
      continue;

    auto existing = installedDb.find(pkg->packageName);
    if (!effectiveOpts.reinstall && existing != installedDb.end() &&
        existing->second.termuxPackage == termuxMode) {
      apm::logger::info("installWithDeps: skipping already installed " +
                        pkg->packageName);
      result.skippedPackages.push_back(pkg->packageName);
      continue;
    }

    std::string debPath;
    std::size_t before = downloadQueue.size();
    if (!ensureDebForPackage(*pkg, debPath, &err, progressCb, &downloadQueue)) {
      result.ok = false;
      result.message =
          "Failed to ensure .deb for " + pkg->packageName + ": " + err;
      apm::logger::error("installWithDeps: " + result.message);
      return false;
    }
    if (downloadQueue.size() > before) {
      downloadPkgNames.push_back(pkg->packageName);
    }

    plannedInstalls.push_back({pkg, debPath});
  }

  if (!downloadQueue.empty()) {
    std::vector<apm::net::DownloadResult> dlResults;
    if (!apm::net::downloadFiles(downloadQueue, dlResults, 3, &err)) {
      std::string msg = err.empty() ? "Parallel download failed" : err;

      for (std::size_t i = 0; i < dlResults.size(); ++i) {
        if (dlResults[i].success)
          continue;
        std::string label;
        if (i < downloadPkgNames.size()) {
          label = downloadPkgNames[i];
        } else if (!dlResults[i].url.empty()) {
          label = dlResults[i].url;
        } else {
          label = "unknown package";
        }
        msg = "Download failed for " + label;
        if (!dlResults[i].errorMsg.empty()) {
          msg += ": " + dlResults[i].errorMsg;
        }
        break;
      }

      result.ok = false;
      result.message = msg;
      apm::logger::error("installWithDeps: " + result.message);
      return false;
    }
  }

  for (const auto &plan : plannedInstalls) {
    if (!plan.pkg)
      continue;

    const auto *pkg = plan.pkg;
    auto existing = installedDb.find(pkg->packageName);
    if (effectiveOpts.reinstall && existing != installedDb.end() &&
        termuxMode && existing->second.termuxPackage) {
      removeTermuxPackageFiles(existing->second, nullptr);
    }

    std::string debPath = plan.debPath;

    // ---------------------------------------------------------
    // SHA256 verification (strict mode)
    // ---------------------------------------------------------
    // Require at least one checksum to be available (SHA256 preferred, else
    // MD5)
    if (pkg->sha256.empty()) {
      auto hasMd5 = pkg->rawFields.find("MD5sum");
      if (hasMd5 == pkg->rawFields.end() || hasMd5->second.empty()) {
        result.ok = false;
        result.message = "Packages metadata missing checksums for " +
                         pkg->packageName + " (no SHA256/MD5)";
        apm::logger::error("installWithDeps: " + result.message);
        return false;
      }
    }

    std::string shaErr;
    if (!verifyDebSha256(*pkg, debPath, &shaErr)) {
      apm::logger::warn("installWithDeps: SHA256 check failed for " +
                        pkg->packageName +
                        "; attempting to re-download and verify again");

      std::string dlErr;
      if (!ensureDebForPackage(*pkg, debPath, &dlErr, progressCb)) {
        result.ok = false;
        result.message = "SHA256 verification failed for " + pkg->packageName +
                         ": " + shaErr;
        if (!dlErr.empty()) {
          result.message += " (re-download failed: " + dlErr + ")";
        }
        apm::logger::error("installWithDeps: " + result.message);
        return false;
      }

      shaErr.clear();
      if (!verifyDebSha256(*pkg, debPath, &shaErr)) {
        result.ok = false;
        result.message = "SHA256 verification failed for " + pkg->packageName +
                         ": " + shaErr;
        apm::logger::error("installWithDeps: " + result.message);
        return false;
      }
    }

    // -----------------------------
    // Optional/Required GPG signature verification for .deb
    // -----------------------------
    const auto sigPolicy = getDebSigPolicy(repoIndices, *pkg);
    if (sigPolicy != apm::repo::DebSignaturePolicy::Disabled) {
      // Use cache keyed by computed SHA256 of the .deb
      std::string debSha;
      std::string hashErr;
      if (apm::crypto::sha256File(debPath, debSha, &hashErr)) {
        std::unordered_map<std::string, SigCacheEntry> cache;
        loadSigCache(cache);
        auto it = cache.find(debSha);
        bool verified = (it != cache.end());
        if (!verified) {
          std::string sigPath;
          std::string sigErr;
          if (!ensureDebSignature(*pkg, debPath, sigPath, &sigErr)) {
            if (sigPolicy == apm::repo::DebSignaturePolicy::Required) {
              result.ok = false;
              result.message = "Missing .deb signature for " + pkg->packageName +
                               (sigErr.empty() ? std::string("") : (": " + sigErr));
              apm::logger::error("installWithDeps: " + result.message);
              return false;
            } else {
              apm::logger::warn("installWithDeps: signature not available for " + pkg->packageName);
            }
          } else {
            std::string vErr;
            std::string fingerprint;
            if (verifyDebGpg(*pkg, debPath, sigPath, &vErr, &fingerprint)) {
              SigCacheEntry e;
              e.sha256 = debSha;
              e.sigType = hasSuffix(sigPath, ".asc") ? "asc" : "gpg";
              e.sigSource = "repo";
              e.sigPath = sigPath;
              e.verifiedBy = fingerprint;
              cache[debSha] = e;
              storeSigCache(cache);
              verified = true;
            } else if (sigPolicy == apm::repo::DebSignaturePolicy::Required) {
              result.ok = false;
              result.message = "GPG verification failed for " + pkg->packageName +
                               (vErr.empty() ? std::string("") : (": " + vErr));
              apm::logger::error("installWithDeps: " + result.message);
              return false;
            } else {
              apm::logger::warn("installWithDeps: GPG verification failed for " + pkg->packageName);
            }
          }
        }
      } else {
        apm::logger::warn("installWithDeps: unable to compute SHA256 for cache key: " + hashErr);
      }
    }

    std::string nameErr;
    if (!apm::security::validatePackageName(pkg->packageName, &nameErr)) {
      result.ok = false;
      result.message = nameErr;
      apm::logger::error("installWithDeps: " + result.message);
      return false;
    }

    bool installAsDependency = (pkg->packageName != rootPackage);
    std::string installRoot;
    if (termuxMode) {
      installRoot = apm::fs::joinPath(apm::config::getTermuxInstalledDir(),
                                      pkg->packageName);
    } else {
      const std::string baseDir = installAsDependency
                                      ? apm::config::getDependenciesDir()
                                      : apm::config::getCommandsDir();
      installRoot = apm::fs::joinPath(baseDir, pkg->packageName);
    }

    if (!installSinglePackage(*pkg, debPath, effectiveOpts, installRoot,
                              &err)) {
      result.ok = false;
      result.message = "Failed to install " + pkg->packageName + ": " + err;
      apm::logger::error("installWithDeps: " + result.message);
      return false;
    }

    // Update status DB in-memory
    apm::status::InstalledPackage ip;
    ip.name = pkg->packageName;
    ip.version = pkg->version;
    ip.architecture = pkg->architecture;
    ip.status = "install ok installed";
    ip.installRoot = installRoot;
    ip.repoUri = pkg->repoUri;
    ip.repoDist = pkg->repoDist;
    ip.repoComponent = pkg->repoComponent;
    ip.depends =
        pkg->depends; // store dependencies for reverse-dep + autoremove
    ip.termuxPackage = termuxMode;
    if (termuxMode) {
      ip.installPrefix = apm::config::getTermuxPrefix();
    }

    const auto existingBeforeInstall = installedDb.find(pkg->packageName);
    const bool hadExistingBeforeInstall =
        existingBeforeInstall != installedDb.end();
    apm::status::InstalledPackage previousPackage;
    if (hadExistingBeforeInstall) {
      previousPackage = existingBeforeInstall->second;
    }

    // Auto-Installed flag:
    //
    // - New root package of this install => manual (autoInstalled=false)
    // - New dependencies => autoInstalled=true
    // - If something was already installed, keep its current flag,
    //   but if the user explicitly installed it as the root, flip to manual.
    if (hadExistingBeforeInstall) {
      // Keep prior autoInstalled flag
      ip.autoInstalled = previousPackage.autoInstalled;

      // If user explicitly installed this as the root, it's not auto
      if (pkg->packageName == rootPackage) {
        ip.autoInstalled = false;
      }

    } else {
      // New install:
      // - root package = manual
      // - anything else = auto-installed
      ip.autoInstalled = (pkg->packageName != rootPackage);
    }

    // Save into DB
    installedDb[ip.name] = ip;

    // Flush to disk (dpkg-style)
    std::string writeErr;
    if (!apm::status::writeStatus(installedDb, &writeErr)) {
      result.ok = false;
      result.message = "Failed to persist installed package state for " +
                       pkg->packageName + ": " + writeErr;

      if (!hadExistingBeforeInstall) {
        std::string rollbackErr;
        if (!removePackagePayload(ip, &rollbackErr)) {
          result.message += "; rollback failed";
          if (!rollbackErr.empty()) {
            result.message += ": " + rollbackErr;
          }
        }
      } else {
        installedDb[ip.name] = previousPackage;
      }

      apm::logger::error("installWithDeps: " + result.message);
      return false;
    }

    result.installedPackages.push_back(pkg->packageName);
  }

  apm::daemon::path::CommandHotloadSummary hotloadSummary;
  if (!apm::daemon::path::rebuild_command_index_and_shims("install",
                                                           &hotloadSummary)) {
    apm::logger::warn("installWithDeps: command hotload rebuild reported "
                      "warnings after install");
  }
  if (!apm::config::isEmulatorMode()) {
    apm::daemon::path::ensureProfileLoaded();
  }

  result.activatedCommands = hotloadSummary.activatedCommands;
  result.namespacedCommands = hotloadSummary.namespacedCommands;
  result.collisionWarnings = hotloadSummary.collisionWarnings;

  std::ostringstream ss;
  ss << "Installed " << result.installedPackages.size() << " package(s)";
  if (!result.installedPackages.empty()) {
    ss << ":";
    for (const auto &name : result.installedPackages) {
      ss << " " << name;
    }
  }

  result.ok = true;
  result.message = ss.str();
  apm::logger::info("installWithDeps: " + result.message);
  return true;
}

// ---------------------------------------------------------------------
// Public removal API
// ---------------------------------------------------------------------

// Remove an installed package, optionally purging metadata or forcing removal
// even when reverse dependencies exist.
bool removePackage(const std::string &packageName, const RemoveOptions &opts,
                   RemoveResult &result) {
  (void)opts; // currently unused, reserved for purge/etc.

  result = RemoveResult{};
  if (packageName.empty()) {
    result.ok = false;
    result.message = "Package name is empty";
    apm::logger::error("removePackage: package name is empty");
    return false;
  }
  std::string nameErr;
  if (!apm::security::validatePackageName(packageName, &nameErr)) {
    result.ok = false;
    result.message = nameErr;
    apm::logger::error("removePackage: " + result.message);
    return false;
  }

  apm::status::InstalledDb db;
  std::string dbErr;
  if (!apm::status::loadStatus(db, &dbErr)) {
    result.ok = false;
    result.message = "Failed to load status DB: " + dbErr;
    apm::logger::error("removePackage: " + result.message);
    return false;
  }

  auto it = db.find(packageName);
  if (it == db.end()) {
    result.ok = true;
    result.message = "Package '" + packageName + "' is not installed";
    apm::logger::info("removePackage: " + result.message);
    return true;
  }

  // Reverse dependency protection: refuse to remove if other installed
  // packages depend on this one, unless opts.force is true.
  if (!opts.force) {
    std::vector<std::string> dependents;

    for (const auto &kv : db) {
      const std::string &otherName = kv.first;
      const apm::status::InstalledPackage &otherPkg = kv.second;

      if (otherName == packageName) {
        continue;
      }
      if (otherPkg.termuxPackage != it->second.termuxPackage) {
        continue;
      }

      for (const auto &depName : otherPkg.depends) {
        if (depName == packageName) {
          dependents.push_back(otherName);
          break;
        }
      }
    }

    if (!dependents.empty()) {
      std::ostringstream oss;
      oss << "Cannot remove '" << packageName << "': required by ";

      std::size_t maxShow = 10;
      for (std::size_t i = 0; i < dependents.size() && i < maxShow; ++i) {
        if (i > 0)
          oss << ", ";
        oss << dependents[i];
      }
      if (dependents.size() > maxShow) {
        oss << " and " << (dependents.size() - maxShow) << " more";
      }

      result.ok = false;
      result.message = oss.str();
      apm::logger::warn("removePackage: " + result.message);
      return false;
    }
  }

  apm::status::InstalledPackage ip = it->second;

  std::string installRoot = ip.installRoot;
  if (installRoot.empty()) {
    if (ip.termuxPackage) {
      installRoot =
          apm::fs::joinPath(apm::config::getTermuxInstalledDir(), packageName);
    } else {
      installRoot =
          apm::fs::joinPath(apm::config::getInstalledDir(), packageName);
    }
  }
  ip.installRoot = installRoot;

  apm::logger::info("removePackage: removing package '" + packageName +
                    "' from " + installRoot);

  apm::status::InstalledDb dbWithPackage = db;
  apm::status::InstalledDb dbWithoutPackage = db;
  dbWithoutPackage.erase(packageName);

  std::string writeErr;
  if (!apm::status::writeStatus(dbWithoutPackage, &writeErr)) {
    result.ok = false;
    result.message = "Failed to persist removal state for " + packageName +
                     ": " + writeErr;
    apm::logger::error("removePackage: " + result.message);
    return false;
  }

  std::string removeErr;
  if (!removePackagePayload(ip, &removeErr)) {
    std::string restoreErr;
    const bool restoredStatus = apm::status::writeStatus(dbWithPackage,
                                                         &restoreErr);
    result.ok = false;
    result.message = removeErr.empty() ? "Failed to remove package payload"
                                       : removeErr;
    if (!restoredStatus) {
      result.message += "; failed to restore status DB entry";
      if (!restoreErr.empty()) {
        result.message += ": " + restoreErr;
      }
    }
    apm::logger::error("removePackage: " + result.message);
    return false;
  }

  apm::daemon::path::CommandHotloadSummary hotloadSummary;
  if (!apm::daemon::path::rebuild_command_index_and_shims("remove",
                                                           &hotloadSummary)) {
    apm::logger::warn("removePackage: command hotload rebuild reported "
                      "warnings after remove");
  }
  if (!apm::config::isEmulatorMode()) {
    apm::daemon::path::ensureProfileLoaded();
  }
  result.activatedCommands = hotloadSummary.activatedCommands;
  result.namespacedCommands = hotloadSummary.namespacedCommands;
  result.collisionWarnings = hotloadSummary.collisionWarnings;

  result.ok = true;
  result.removedPackages.push_back(packageName);
  result.message = "Removed package: " + packageName;

  apm::logger::info("removePackage: " + result.message);
  return true;
}

// Remove auto-installed packages that are no longer required by any installed
// package. Repeat until no new orphaned auto-installed packages are found.
bool autoremove(const RemoveOptions &opts, AutoremoveResult &result) {
  result = AutoremoveResult{};
  std::vector<std::string> removed;

  while (true) {
    apm::status::InstalledDb db;
    std::string dbErr;
    if (!apm::status::loadStatus(db, &dbErr)) {
      result.ok = false;
      result.message = "Failed to load status DB: " + dbErr;
      apm::logger::error("autoremove: " + result.message);
      return false;
    }

    std::vector<std::string> candidates;
    candidates.reserve(db.size());

    for (const auto &kv : db) {
      const std::string &name = kv.first;
      const auto &pkg = kv.second;
      if (!pkg.autoInstalled)
        continue;

      bool requiredByInstalled = false;
      for (const auto &otherKv : db) {
        if (otherKv.first == name)
          continue;
        const auto &other = otherKv.second;
        if (other.termuxPackage != pkg.termuxPackage)
          continue;

        for (const auto &depName : other.depends) {
          if (depName == name) {
            requiredByInstalled = true;
            break;
          }
        }
        if (requiredByInstalled)
          break;
      }

      if (!requiredByInstalled) {
        candidates.push_back(name);
      }
    }

    if (candidates.empty()) {
      break;
    }

    bool removedAny = false;
    for (const auto &name : candidates) {
      RemoveResult removeResult;
      if (!removePackage(name, opts, removeResult)) {
        result.ok = false;
        result.message = removeResult.message.empty()
                             ? "Failed to autoremove " + name
                             : removeResult.message;
        apm::logger::error("autoremove: " + result.message);
        return false;
      }

      if (!removeResult.removedPackages.empty()) {
        removedAny = true;
        for (const auto &pkgName : removeResult.removedPackages) {
          if (std::find(removed.begin(), removed.end(), pkgName) ==
              removed.end()) {
            removed.push_back(pkgName);
          }
        }
      }
    }

    if (!removedAny) {
      break;
    }
  }

  result.ok = true;
  result.removedPackages = removed;

  if (removed.empty()) {
    result.message = "No auto-installed packages to remove";
  } else {
    std::ostringstream oss;
    oss << "Autoremoved " << removed.size() << " package(s): ";
    for (std::size_t i = 0; i < removed.size(); ++i) {
      if (i > 0)
        oss << " ";
      oss << removed[i];
    }
    result.message = oss.str();
  }

  apm::logger::info("autoremove: " + result.message);
  return true;
}

// ---------------------------------------------------------------------
// Upgrade
// ---------------------------------------------------------------------

// Rebuild a target upgrade set (either provided or inferred) and reuse
// installWithDeps to perform each upgrade with dependency resolution.
bool upgradePackages(const apm::repo::RepoIndexList &repoIndices,
                     const std::vector<std::string> &targets,
                     const UpgradeOptions &opts, UpgradeResult &result) {
  result = UpgradeResult{};

  if (repoIndices.empty()) {
    result.ok = false;
    result.message = "No repository indices loaded (run 'apm update')";
    apm::logger::error("upgradePackages: " + result.message);
    return false;
  }

  const std::string arch = determineRepoArch(repoIndices);

  // Load current installed DB
  apm::status::InstalledDb db;
  std::string dbErr;
  if (!apm::status::loadStatus(db, &dbErr)) {
    result.ok = false;
    result.message = "Failed to load status DB: " + dbErr;
    apm::logger::error("upgradePackages: " + result.message);
    return false;
  }

  // Build list of packages to consider
  std::vector<std::string> toCheck;

  if (!targets.empty()) {
    // Partial upgrade: only these packages
    for (const auto &name : targets) {
      auto it = db.find(name);
      if (it == db.end()) {
        result.skippedPackages.push_back(name + " (not installed)");
        continue;
      }
      toCheck.push_back(name);
    }
  } else {
    // Full upgrade: all installed packages
    toCheck.reserve(db.size());
    for (const auto &kv : db) {
      if (kv.second.appPackage)
        continue;
      toCheck.push_back(kv.first);
    }
  }

  if (toCheck.empty()) {
    if (targets.empty()) {
      result.ok = true;
      result.message = "No installed packages to upgrade";
    } else {
      result.ok = true;
      result.message = "No matching installed packages to upgrade";
    }
    return true;
  }

  std::unordered_map<std::string, const apm::repo::PackageEntry *>
      debCandidates;
  std::unordered_map<std::string, const apm::repo::PackageEntry *>
      termuxCandidates;
  debCandidates.reserve(toCheck.size());
  termuxCandidates.reserve(toCheck.size());

  for (const auto &idx : repoIndices) {
    if (idx.source.format == apm::repo::RepoFormat::App)
      continue;
    bool idxTermux = idx.source.isTermuxRepo ||
                     idx.source.format == apm::repo::RepoFormat::Termux;

    if (idxTermux) {
      for (const auto &pkg : idx.packages) {
        if (pkg.isTermuxPackage && !pkg.packageName.empty()) {
          termuxCandidates.emplace(pkg.packageName, &pkg);
        }
      }
      continue;
    }

    if (arch.empty()) {
      for (const auto &pkg : idx.packages) {
        if (!pkg.packageName.empty()) {
          debCandidates.emplace(pkg.packageName, &pkg);
        }
      }
      continue;
    }

    std::unordered_map<std::string, const apm::repo::PackageEntry *>
        idxArchCandidates;
    std::unordered_map<std::string, const apm::repo::PackageEntry *>
        idxAllCandidates;
    idxArchCandidates.reserve(idx.packages.size());
    idxAllCandidates.reserve(idx.packages.size());

    for (const auto &pkg : idx.packages) {
      if (pkg.packageName.empty()) {
        continue;
      }
      if (pkg.architecture == arch) {
        idxArchCandidates.emplace(pkg.packageName, &pkg);
      } else if (pkg.architecture == "all") {
        idxAllCandidates.emplace(pkg.packageName, &pkg);
      }
    }

    for (const auto &entry : idxArchCandidates) {
      debCandidates.emplace(entry.first, entry.second);
    }
    for (const auto &entry : idxAllCandidates) {
      debCandidates.emplace(entry.first, entry.second);
    }
  }

  // Helper to find candidate package entry
  auto findCandidate = [&](const std::string &name,
                           bool termux) -> const apm::repo::PackageEntry * {
    const auto &candidates = termux ? termuxCandidates : debCandidates;
    auto it = candidates.find(name);
    return it == candidates.end() ? nullptr : it->second;
  };

  // Iterate and upgrade
  for (const auto &name : toCheck) {
    auto it = db.find(name);
    if (it == db.end()) {
      // should not happen, but be safe
      result.skippedPackages.push_back(name + " (not installed anymore)");
      continue;
    }

    const auto &installedPkg = it->second;
    const auto *candidate = findCandidate(name, installedPkg.termuxPackage);

    if (!candidate) {
      result.skippedPackages.push_back(name + " (no candidate in repos)");
      continue;
    }

    // Compare versions
    if (!installedPkg.version.empty()) {
      int cmp = compareVersionSimple(candidate->version, installedPkg.version);
      if (cmp <= 0) {
        // candidate <= installed => nothing to upgrade
        result.skippedPackages.push_back(name + " (up-to-date)");
        continue;
      }
    }

    if (opts.simulate) {
      result.upgradedPackages.push_back(name);
      continue;
    }

    // Perform the actual upgrade via installWithDeps.
    InstallOptions iopts;
    iopts.simulate = false;
    iopts.reinstall = true;
    iopts.isTermuxPackage = installedPkg.termuxPackage;

    InstallResult ires;
    if (!installWithDeps(repoIndices, name, iopts, ires)) {
      result.ok = false;
      result.message = "Failed to upgrade " + name + ": " + ires.message;
      apm::logger::error("upgradePackages: " + result.message);
      return false;
    }

    // Record upgraded root package; dependencies will come along implicitly
    result.upgradedPackages.push_back(name);
  }

  result.ok = true;

  if (result.upgradedPackages.empty()) {
    result.message = "No packages were upgraded";
  } else {
    std::ostringstream ss;
    ss << "Upgraded " << result.upgradedPackages.size() << " package(s)";
    result.message = ss.str();
  }

  return true;
}

} // namespace apm::install
