// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <memory>
#include <string>
#include <sys/types.h>
#include <vector>

struct selabel_handle;

namespace apm::ams {

struct ModulePolicy {
  std::vector<std::string> cil;
  std::string fileContexts;
};

// The presence of selinux/ opts the module into boot-time activation.
bool hasModulePolicy(const std::string &dir);
bool readModulePolicy(const std::string &dir, ModulePolicy &policy,
                      std::string &error);
bool policyReady(const std::string &dir);
bool markPolicyReady(const std::string &dir);
bool clearPolicyReady(const std::string &dir);

using FileContexts = std::shared_ptr<selabel_handle>;
FileContexts openFileContexts(const std::string &path);
bool lookupFileContext(const FileContexts &contexts, const std::string &path,
                       mode_t mode, std::string &label);

struct OverlayLayer {
  std::string path;
  FileContexts contexts;
};

} // namespace apm::ams
