/*
 * APM - Android Package Manager
 *
 * Skidworks Open-Engineering - Software Branch
 * Copyright (C) 2027 Skidworks Open-Engineering
 *
 * File: amsd.cpp
 * Purpose: Implement the AMS daemon entrypoint, including boot counter handling,
 *          safe mode detection, overlay application, and IPC server startup.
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
#include "config.hpp"
#include "fs.hpp"
#include "ipc_server.hpp"
#include "logger.hpp"
#include "request_dispatcher.hpp"
#include "security.hpp"
#include "security_manager.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <iostream>
#include <signal.h>
#include <stdio.h>
#include <string>
#include <thread>
#include <unistd.h>

namespace {

constexpr const char *kLogFileTag = "amsd.cpp";

std::atomic<apm::amsd::IpcServer *> g_server{nullptr};

bool dataDirsReady() {
  // Init must set the encryption policy on each top-level directory before
  // the logger or security helpers can populate it, even on a daemon retry.
  return access("/data", R_OK | W_OK | X_OK) == 0 &&
         apm::fs::isDirectory(apm::config::getApmRoot()) &&
         apm::fs::isDirectory(apm::config::getModuleRuntimeDir());
}

void waitForDataReady() {
  using namespace std::chrono_literals;
  while (!dataDirsReady()) {
    std::cerr << "amsd: waiting for init to prepare data directories..." << std::endl;
    std::this_thread::sleep_for(5s);
  }
}

void handleSignal(int) {
  apm::amsd::IpcServer *server = g_server.load(std::memory_order_acquire);
  if (server)
    server->stop();
}

bool installSignalHandlers() {
  struct sigaction sa {};
  sa.sa_handler = handleSignal;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;

  if (::sigaction(SIGTERM, &sa, nullptr) != 0) {
    apm::logger::error(std::string(kLogFileTag) +
                       ": failed to install SIGTERM handler: " +
                       std::strerror(errno));
    return false;
  }

  if (::sigaction(SIGINT, &sa, nullptr) != 0) {
    apm::logger::error(std::string(kLogFileTag) +
                       ": failed to install SIGINT handler: " +
                       std::strerror(errno));
    return false;
  }

  return true;
}

std::string buildLogFilePath() {
  std::string logDir = apm::config::getModuleLogsDir();
  apm::fs::createDirs(logDir);
  return apm::fs::joinPath(logDir, "amsd.log");
}

std::string trimAsciiWhitespace(std::string value) {
  while (!value.empty() &&
         (value.back() == '\n' || value.back() == '\r' || value.back() == ' ' ||
          value.back() == '\t')) {
    value.pop_back();
  }
  std::size_t start = 0;
  while (start < value.size() &&
         (value[start] == ' ' || value[start] == '\t' ||
          value[start] == '\n' || value[start] == '\r')) {
    ++start;
  }
  if (start > 0)
    value.erase(0, start);
  return value;
}

bool readSystemProperty(const std::string &name, std::string *valueOut) {
  if (name.empty() || !valueOut)
    return false;

  std::string cmd = "getprop " + name;
  const bool debugEnabled = apm::logger::isDebugEnabled();
  if (debugEnabled) {
    apm::logger::debug(std::string(kLogFileTag) +
                       ": readSystemProperty exec='" + cmd + "'");
  }
  FILE *pipe = ::popen(cmd.c_str(), "r");
  if (!pipe)
    return false;

  std::string output;
  char buf[128];
  while (::fgets(buf, sizeof(buf), pipe) != nullptr) {
    output += buf;
  }

  const int rc = ::pclose(pipe);
  if (debugEnabled) {
    apm::logger::debug(std::string(kLogFileTag) +
                       ": readSystemProperty result name='" + name +
                       "' rc=" + std::to_string(rc) + " raw='" + output + "'");
  }

  if (rc != 0)
    return false;

  *valueOut = trimAsciiWhitespace(output);
  return true;
}

bool writeSystemProperty(const std::string &name, const std::string &value) {
  std::string cmd = "setprop " + name + " " + value;
  const bool debugEnabled = apm::logger::isDebugEnabled();
  if (debugEnabled) {
    apm::logger::debug(std::string(kLogFileTag) +
                       ": writeSystemProperty exec='" + cmd + "'");
  }
  const int rc = ::system(cmd.c_str());
  if (debugEnabled) {
    apm::logger::debug(std::string(kLogFileTag) +
                       ": writeSystemProperty result name='" + name +
                       "' rc=" + std::to_string(rc) + "'");
  }
  return rc == 0;
}

} // namespace

int main(int argc, char **argv) {
  std::string socketPathOverride;
  bool debugMode = false;
  bool emulatorMode = false;
  bool bootApplyMode = false;

  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg == "--socket" && i + 1 < argc) {
      socketPathOverride = argv[++i];
    } else if (arg == "--debug" || arg == "-d") {
      debugMode = true;
    } else if (arg == "--emulator") {
#ifndef APM_EMULATOR_MODE
      std::cerr << "Error: This binary was not compiled with emulator support.\n";
      return 1;
#else
      emulatorMode = true;
#endif
    } else if (arg == "--boot-apply") {
      bootApplyMode = true;
    } else if (arg == "--help" || arg == "-h") {
      std::cout << "amsd - APM Module System daemon\n"
                << "Usage: amsd [--socket <path>] [--debug] [--boot-apply]";
#ifdef APM_EMULATOR_MODE
      std::cout << " [--emulator]";
#endif
      std::cout << "\n";
      return 0;
    }
  }

#ifdef APM_EMULATOR_MODE
  if (!emulatorMode) {
    std::cerr << "Error: This binary was compiled with emulator support.\n"
              << "You must run it with the --emulator flag.\n";
    return 1;
  }
#else
  if (emulatorMode) {
    std::cerr << "Error: Emulator mode requested but not compiled in.\n";
    return 1;
  }
#endif

  if (bootApplyMode && emulatorMode) {
    std::cerr << "Error: --boot-apply is only available on Android.\n";
    return 1;
  }

  apm::config::setEmulatorMode(emulatorMode);

  const std::string socketPath = socketPathOverride.empty()
                                     ? apm::config::getAmsdSocketPath()
                                     : socketPathOverride;

  if (bootApplyMode) {
    // Init is waiting for us. Only the asynchronous daemon can retry.
    if (!dataDirsReady()) {
      std::cerr << "amsd: boot preflight skipped, data directories unavailable\n";
      return 1;
    }
  } else if (!emulatorMode) {
    waitForDataReady();
  }

  apm::logger::setLogFile(buildLogFilePath());
  apm::logger::setDebugControlFile(apm::config::getDebugFlagFile());
  apm::logger::setMinLogLevel(debugMode ? apm::logger::Level::Debug
                                        : apm::logger::Level::Info);

  std::string securityErr;
  if (!apm::security::ensureSecurityDir(&securityErr)) {
    apm::logger::error("amsd: failed to secure security directory: " +
                       securityErr);
    return 1;
  }

  apm::logger::info("amsd starting");
  apm::logger::info("amsd: debug control file = " +
                    apm::config::getDebugFlagFile());
  if (debugMode)
    apm::logger::info("amsd: DEBUG mode enabled");
  if (emulatorMode)
    apm::logger::info("amsd: EMULATOR mode enabled");

  apm::ams::ModuleManager moduleManager;

  const std::string counterPath = "/data/ams/.amsd_boot_counter";
  const std::string thresholdPath = "/data/ams/.amsd_safe_mode_threshold";
  const std::string safeModeFlag = "/data/ams/.amsd_safe_mode";

  std::string bootApplyReady;
  const bool bootApplyCompleted =
      !emulatorMode && !bootApplyMode &&
      readSystemProperty("amsd.overlays.ready", &bootApplyReady) &&
      bootApplyReady == "1";
  std::uint64_t threshold =
      apm::ams::ModuleManager::getBootThreshold(thresholdPath, 3);
  std::uint64_t bootCount =
      apm::ams::ModuleManager::getBootCounter(counterPath);
  const bool safeModeFlagActive =
      apm::ams::ModuleManager::isSafeModeActive(safeModeFlag);
  const bool safeMode = (bootCount >= threshold) || safeModeFlagActive;

  if (bootApplyMode || !bootApplyCompleted)
    apm::ams::ModuleManager::incrementBootCounter(counterPath, &bootCount);

  if (safeMode) {
    apm::logger::warn("amsd: safe mode active (boot counter=" +
                      std::to_string(bootCount) +
                      ", threshold=" + std::to_string(threshold) + ")");
    apm::ams::ModuleManager::enterSafeMode(safeModeFlag);
  }

  bool overlaysOk = false;
  if (!safeMode) {
    // Policy changes are boot-only. A service restart can see overlays
    // already mounted over the ROM's compiler or policy files.
    const bool firstBootPass =
        !emulatorMode && (bootApplyMode || !bootApplyCompleted);
    std::string overlayErr;
    if (bootApplyCompleted) {
      overlaysOk = true;
    } else {
      overlaysOk = firstBootPass ? moduleManager.applyBootModules(&overlayErr)
                                 : moduleManager.applyEnabledModules(&overlayErr);
    }
    if (!overlaysOk && !overlayErr.empty()) {
      apm::logger::error("amsd: failed to apply overlays: " + overlayErr);
    }

    if (bootApplyMode) {
      if (!writeSystemProperty("amsd.overlays.ready",
                               overlaysOk ? "1" : "0")) {
        apm::logger::warn("amsd: failed to publish boot overlay status");
      }
      if (!overlaysOk)
        return 1;
      apm::logger::info("amsd: boot overlays applied synchronously");
      return 0;
    }

    if (!overlaysOk) {
      moduleManager.startPartitionMonitor();
    } else {
      apm::logger::info(
          "amsd: overlays applied at startup; skipping partition monitor");
    }

    if (overlaysOk) {
      moduleManager.startEnabledModules();
    }
  } else {
    apm::logger::info("amsd: skipping module loading due to safe mode");
  }

  if (bootApplyMode) {
    if (!writeSystemProperty("amsd.overlays.ready", "1"))
      apm::logger::warn("amsd: failed to publish safe-mode boot status");
    return 0;
  }

  apm::amsd::SecurityManager securityManager;
  apm::amsd::RequestDispatcher dispatcher(moduleManager, securityManager);
  apm::amsd::IpcServer server(socketPath, dispatcher);
  g_server.store(&server, std::memory_order_release);
  if (!installSignalHandlers()) {
    g_server.store(nullptr, std::memory_order_release);
    moduleManager.stopPartitionMonitor();
    return 1;
  }

  if (!server.start()) {
    apm::logger::error("amsd: failed to start IPC server");
    moduleManager.stopPartitionMonitor();
    g_server.store(nullptr, std::memory_order_release);
    return 1;
  }

  auto markBootSuccess = [&]() {
    if (!apm::ams::ModuleManager::resetBootCounter(counterPath)) {
      apm::logger::warn("amsd: failed to reset boot counter");
    }

    if (safeMode) {
      if (!apm::ams::ModuleManager::clearSafeMode(safeModeFlag)) {
        apm::logger::warn("amsd: failed to clear safe mode flag");
      } else {
        apm::logger::info(
            "amsd: cleared safe mode flag; modules will retry next boot");
      }
    } else if (overlaysOk) {
      apm::ams::ModuleManager::clearSafeMode(safeModeFlag);
    }
  };

  std::atomic<bool> bootWatcherStop{false};
  std::thread bootWatcher;
  if (emulatorMode) {
    markBootSuccess();
  } else {
    bootWatcher = std::thread([&]() {
      while (!bootWatcherStop.load()) {
        std::string bootCompleted;
        if (readSystemProperty("sys.boot_completed", &bootCompleted) &&
            bootCompleted == "1") {
          apm::logger::info(
              "amsd: observed sys.boot_completed=1; marking boot as successful");
          markBootSuccess();
          return;
        }
        std::this_thread::sleep_for(std::chrono::seconds(5));
      }
    });
  }

  if (!writeSystemProperty("amsd.ready", "1"))
    apm::logger::error("amsd: failed to publish IPC readiness");

  server.run();
  bootWatcherStop.store(true);
  if (bootWatcher.joinable())
    bootWatcher.join();
  moduleManager.stopPartitionMonitor();
  g_server.store(nullptr, std::memory_order_release);

  return 0;
}
