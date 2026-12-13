/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "Win32PowerSyscall.h"

#include "ServiceBroker.h"
#include "application/Application.h"
#include "powermanagement/PowerManager.h"
#include "utils/SystemInfo.h"
#include "utils/log.h"

#include "platform/win32/WIN32Util.h"

#include <atomic>

#include <PowrProf.h>
#include <windows.h>

namespace
{
class CKeepAwakeRequest
{
public:
  CKeepAwakeRequest()
  {
    wchar_t reason[] = L"Kodi active media or screensaver inhibit";
    POWER_REQUEST_CONTEXT context = {};
    context.Version = POWER_REQUEST_CONTEXT_VERSION;
    context.Flags = POWER_REQUEST_CONTEXT_SIMPLE_STRING;
    context.Reason.SimpleReasonString = reason;
    m_request = PowerCreateRequest(&context);
  }

  ~CKeepAwakeRequest()
  {
    Reset();
    if (m_request != INVALID_HANDLE_VALUE)
      CloseHandle(m_request);
  }

  bool IsActive() const { return m_active; }

  void Reset()
  {
    if (m_active)
      Set(false);
  }

  void Set(bool active)
  {
    if (m_request == INVALID_HANDLE_VALUE || m_active == active)
      return;

    if (active)
    {
      PowerSetRequest(m_request, PowerRequestSystemRequired);
      PowerSetRequest(m_request, PowerRequestDisplayRequired);
    }
    else
    {
      PowerClearRequest(m_request, PowerRequestDisplayRequired);
      PowerClearRequest(m_request, PowerRequestSystemRequired);
    }
    m_active = active;
  }

private:
  HANDLE m_request{INVALID_HANDLE_VALUE};
  std::atomic_bool m_active{false};
};

CKeepAwakeRequest& GetKeepAwakeRequest()
{
  static CKeepAwakeRequest request;
  return request;
}
} // namespace

extern HWND g_hWnd;

bool CWin32PowerSyscall::m_OnResume = false;
bool CWin32PowerSyscall::m_OnSuspend = false;
bool CWin32PowerSyscall::m_suspendReported = false;
bool CWin32PowerSyscall::m_modernStandbyDisplayOff = false;

IPowerSyscall* CWin32PowerSyscall::CreateInstance()
{
  return new CWin32PowerSyscall();
}

void CWin32PowerSyscall::Register()
{
  IPowerSyscall::RegisterPowerSyscall(CWin32PowerSyscall::CreateInstance);
}

bool CWin32PowerStateWorker::QueryStateChange(PowerState state)
{
  if (!IsRunning())
    return false;

  if (m_state.exchange(state) != state)
  {
    m_queryEvent.Set();
    return true;
  }

  return false;
}

void CWin32PowerStateWorker::Process(void)
{
  while (!m_bStop)
  {
    if (AbortableWait(m_queryEvent) == WAIT_SIGNALED)
    {
      PowerManagement(m_state.load());
      m_state.exchange(POWERSTATE_NONE);
      m_queryEvent.Reset();
    }
  }
}

bool CWin32PowerStateWorker::PowerManagement(PowerState State)
{
  static bool gotShutdownPrivileges = false;
  if (!gotShutdownPrivileges)
  {
    HANDLE hToken;
    // Get a token for this process.
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &hToken))
    {
      // Get the LUID for the shutdown privilege.
      TOKEN_PRIVILEGES tkp = {};
      if (LookupPrivilegeValue(NULL, SE_SHUTDOWN_NAME, &tkp.Privileges[0].Luid))
      {
        tkp.PrivilegeCount = 1;  // one privilege to set
        tkp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        // Get the shutdown privilege for this process.
        if (AdjustTokenPrivileges(hToken, FALSE, &tkp, 0, (PTOKEN_PRIVILEGES)NULL, 0))
          gotShutdownPrivileges = true;
      }
      CloseHandle(hToken);
    }

    if (!gotShutdownPrivileges)
      return false;
  }

  switch (State)
  {
  case POWERSTATE_HIBERNATE:
    CLog::Log(LOGINFO, "Asking Windows to hibernate...");
    return SetSuspendState(true, true, false) == TRUE;
  case POWERSTATE_SUSPEND:
  {
    // SetSuspendState does not enter S0 low power idle (Modern Standby).
    // Turning the display off starts the same Screen Off phase as the
    // Start menu's Sleep action on those systems.
    SYSTEM_POWER_CAPABILITIES capabilities = {};
    if (GetPwrCapabilities(&capabilities) == TRUE && capabilities.AoAc == TRUE)
    {
      CLog::Log(LOGINFO, "Asking Windows to enter Modern Standby...");
      if (!g_hWnd)
        return false;
      return SendMessage(g_hWnd, WM_SYSCOMMAND, SC_MONITORPOWER, static_cast<LPARAM>(2)) == 0;
    }
    CLog::Log(LOGINFO, "Asking Windows to suspend...");
    return SetSuspendState(false, true, false) == TRUE;
  }
  case POWERSTATE_SHUTDOWN:
    CLog::Log(LOGINFO, "Shutdown Windows...");
    return InitiateShutdownW(NULL, NULL, 0,
                             SHUTDOWN_HYBRID | SHUTDOWN_INSTALL_UPDATES | SHUTDOWN_POWEROFF,
                             SHTDN_REASON_MAJOR_APPLICATION | SHTDN_REASON_MINOR_OTHER |
                                 SHTDN_REASON_FLAG_PLANNED) == ERROR_SUCCESS;
  case POWERSTATE_REBOOT:
    CLog::Log(LOGINFO, "Rebooting Windows...");
    return InitiateShutdownW(NULL, NULL, 0, SHUTDOWN_INSTALL_UPDATES | SHUTDOWN_RESTART,
                             SHTDN_REASON_MAJOR_APPLICATION | SHTDN_REASON_MINOR_OTHER |
                                 SHTDN_REASON_FLAG_PLANNED) == ERROR_SUCCESS;
  default:
    CLog::Log(LOGERROR, "Unknown PowerState called.");
    return false;
  }
}


CWin32PowerSyscall::CWin32PowerSyscall()
{
  m_hascapabilities = GetPwrCapabilities(&m_capabilities);
  m_worker.Create();
}

CWin32PowerSyscall::~CWin32PowerSyscall()
{
  if (m_worker.IsRunning())
    m_worker.StopThread();
}

bool CWin32PowerSyscall::Powerdown()
{
  return m_worker.QueryStateChange(POWERSTATE_SHUTDOWN);
}
bool CWin32PowerSyscall::Suspend()
{
  if (m_hascapabilities && m_capabilities.AoAc == TRUE)
    HandleModernStandbyDisplayState(false);
  return m_worker.QueryStateChange(POWERSTATE_SUSPEND);
}

void CWin32PowerSyscall::HandleModernStandbyDisplayState(bool displayOn)
{
  SYSTEM_POWER_CAPABILITIES capabilities = {};
  if (GetPwrCapabilities(&capabilities) != TRUE || capabilities.AoAc != TRUE)
    return;

  if (displayOn)
  {
    m_modernStandbyDisplayOff = false;
    // Same as the regular wake path. RestorePlayerState() consumes the saved
    // item, so a later OnWake() cannot start playback a second time.
    CServiceBroker::GetPowerManager().RestorePlayerState();
  }
  else
  {
    // Same as the regular sleep path: remember the playback position and stop
    // before Windows enters the Screen Off phase.
    m_modernStandbyDisplayOff = true;
    CServiceBroker::GetPowerManager().StorePlayerState();
    g_application.StopPlaying();
    GetKeepAwakeRequest().Reset();
  }
}
bool CWin32PowerSyscall::Hibernate()
{
  return m_worker.QueryStateChange(POWERSTATE_HIBERNATE);
}
bool CWin32PowerSyscall::Reboot()
{
  return m_worker.QueryStateChange(POWERSTATE_REBOOT);
}

bool CWin32PowerSyscall::CanPowerdown()
{
  return true;
}
bool CWin32PowerSyscall::CanSuspend()
{
  if (m_hascapabilities)
    return (m_capabilities.SystemS1 == TRUE || m_capabilities.SystemS2 == TRUE ||
            m_capabilities.SystemS3 == TRUE || m_capabilities.AoAc == TRUE);
  return true;
}
bool CWin32PowerSyscall::CanHibernate()
{
  if (m_hascapabilities)
    return (m_capabilities.SystemS4 == TRUE && m_capabilities.HiberFilePresent == TRUE);
  return true;
}
bool CWin32PowerSyscall::CanReboot()
{
  return true;
}

int CWin32PowerSyscall::BatteryLevel()
{
  SYSTEM_POWER_STATUS SystemPowerStatus;
  if (GetSystemPowerStatus(&SystemPowerStatus) && SystemPowerStatus.BatteryLifePercent != 255)
      return SystemPowerStatus.BatteryLifePercent;
  return 0;
}

void CWin32PowerSyscall::SetKeepAwake(bool active)
{
  auto& request = GetKeepAwakeRequest();
  const bool wasActive = request.IsActive();
  const bool shouldBeActive = active && !m_modernStandbyDisplayOff;
  request.Set(shouldBeActive);
  if (wasActive && !shouldBeActive && !m_modernStandbyDisplayOff)
    ResetSystemIdleTimer();
}

void CWin32PowerSyscall::ResetKeepAwake()
{
  GetKeepAwakeRequest().Reset();
}

void CWin32PowerSyscall::ResetSystemIdleTimer()
{
  SetThreadExecutionState(ES_SYSTEM_REQUIRED);
}

bool CWin32PowerSyscall::PumpPowerEvents(IPowerEventsCallback *callback)
{
  if (m_OnSuspend)
  {
    callback->OnSleep();
    m_OnSuspend = false;
    return true;
  }
  else if (m_OnResume)
  {
    callback->OnWake();
    m_OnResume = false;
    m_suspendReported = false;
    m_modernStandbyDisplayOff = false;
    return true;
  }
  else
    return false;
}
