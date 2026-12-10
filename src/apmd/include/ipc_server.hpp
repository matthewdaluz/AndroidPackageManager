/*
 * APM - Android Package Manager
 *
 * Skidworks Open-Engineering - Software Branch
 * Copyright (C) 2027 Skidworks Open-Engineering
 *
 * File: ipc_server.hpp
 * Purpose: Declare the UNIX domain socket server that accepts CLI connections for apmd.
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

#pragma once

#include "ams/module_manager.hpp"
#include "security_manager.hpp"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <string>
#include <sys/types.h>

namespace apm::ipc {

class IpcServer {
public:
  IpcServer(const std::string &socketPath,
            apm::ams::ModuleManager &moduleManager);
  ~IpcServer();

  // Create/bind/listen on the UNIX socket.
  bool start();

  // Blocking event loop: accept clients until stop() is called from another
  // thread or process exit.
  void run();

  // Signal the server to stop accepting clients.
  void stop();

private:
  int m_listenFd;
  std::string m_socketPath;
  std::atomic<bool> m_running;
  apm::ams::ModuleManager &m_moduleManager;
  apm::daemon::SecurityManager m_securityManager;
  std::mutex m_dispatchMutex;
  int m_sessionLeaderFd = -1;
  uid_t m_sessionUid = 0;
  std::string m_sessionToken;
  std::mutex m_clientMutex;
  std::condition_variable m_clientCv;
  std::size_t m_activeClients = 0;

  bool startClientWorker(int clientFd);
  void waitForClients();
  void rememberSessionPeer(int clientFd, const std::string &token);
  bool matchesSessionPeer(int clientFd) const;
  void handleClient(int clientFd);
};

} // namespace apm::ipc
