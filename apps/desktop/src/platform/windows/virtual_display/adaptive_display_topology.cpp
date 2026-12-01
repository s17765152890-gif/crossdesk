#include "adaptive_display_topology.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <optional>
#include <string_view>

#include "../executable_path.h"
#include "usbmmidd_virtual_display.h"

namespace crossdesk {
namespace {

constexpr UINT32 kQueryFlags = QDC_ONLY_ACTIVE_PATHS | QDC_VIRTUAL_MODE_AWARE;
constexpr UINT32 kSetFlags = SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_VIRTUAL_MODE_AWARE;
constexpr UINT32 kMaxPaths = 64;
constexpr UINT32 kMaxModes = 256;
constexpr DWORD kRecoveryWaitMs = 4500;

struct CloseWinHandle {
  HANDLE value = nullptr;
  ~CloseWinHandle() { if (value) CloseHandle(value); }
};

struct SavedTopology {
  DWORD parent_id = 0;
  bool release_on_exit = false;
  UINT32 path_count = 0;
  UINT32 mode_count = 0;
  DISPLAYCONFIG_PATH_INFO paths[kMaxPaths]{};
  DISPLAYCONFIG_MODE_INFO modes[kMaxModes]{};
};

using Paths = std::vector<DISPLAYCONFIG_PATH_INFO>;
using Modes = std::vector<DISPLAYCONFIG_MODE_INFO>;

LONG QueryActive(Paths& paths, Modes& modes) {
  LONG status = ERROR_INSUFFICIENT_BUFFER;
  for (int retry = 0; retry < 4 && status == ERROR_INSUFFICIENT_BUFFER; ++retry) {
    UINT32 path_count = 0, mode_count = 0;
    status = GetDisplayConfigBufferSizes(kQueryFlags, &path_count, &mode_count);
    if (status != ERROR_SUCCESS) return status;
    if (!path_count || !mode_count || path_count > kMaxPaths || mode_count > kMaxModes)
      return ERROR_NOT_SUPPORTED;
    paths.resize(path_count);
    modes.resize(mode_count);
    status = QueryDisplayConfig(kQueryFlags, &path_count, paths.data(),
                                &mode_count, modes.data(), nullptr);
    if (status == ERROR_SUCCESS) {
      paths.resize(path_count);
      modes.resize(mode_count);
      return paths.empty() ? ERROR_NOT_FOUND : ERROR_SUCCESS;
    }
  }
  return status;
}

std::wstring SourceName(const DISPLAYCONFIG_PATH_INFO& path) {
  DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
  source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
  source.header.size = sizeof(source);
  source.header.adapterId = path.sourceInfo.adapterId;
  source.header.id = path.sourceInfo.id;
  if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS) return {};
  return source.viewGdiDeviceName;
}

bool MatchesTarget(const DISPLAYCONFIG_PATH_INFO& a, const DISPLAYCONFIG_PATH_INFO& b) {
  return a.targetInfo.adapterId.HighPart == b.targetInfo.adapterId.HighPart &&
         a.targetInfo.adapterId.LowPart == b.targetInfo.adapterId.LowPart &&
         a.targetInfo.id == b.targetInfo.id;
}

UINT32 SourceModeIndex(const DISPLAYCONFIG_PATH_INFO& path) {
  return path.flags & DISPLAYCONFIG_PATH_SUPPORT_VIRTUAL_MODE
      ? path.sourceInfo.sourceModeInfoIdx : path.sourceInfo.modeInfoIdx;
}

const DISPLAYCONFIG_SOURCE_MODE* SourceMode(const DISPLAYCONFIG_PATH_INFO& path,
                                            const DISPLAYCONFIG_MODE_INFO* modes,
                                            size_t count) {
  const auto index = SourceModeIndex(path);
  return index < count && modes[index].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE
      ? &modes[index].sourceMode : nullptr;
}

// Compact the mode list and put the sole source at the primary desktop origin.
bool MakeSinglePath(DISPLAYCONFIG_PATH_INFO& path, Modes& modes) {
  const bool aware = (path.flags & DISPLAYCONFIG_PATH_SUPPORT_VIRTUAL_MODE) != 0;
  const UINT32 source = SourceModeIndex(path);
  if (!SourceMode(path, modes.data(), modes.size())) return false;
  const UINT32 target = aware ? path.targetInfo.targetModeInfoIdx : path.targetInfo.modeInfoIdx;
  Modes selected{modes[source]};
  selected.front().sourceMode.position = {0, 0};
  const bool has_target = target < modes.size() &&
      modes[target].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET;
  if (has_target) selected.push_back(modes[target]);
  if (aware) {
    path.sourceInfo.sourceModeInfoIdx = 0;
    path.sourceInfo.cloneGroupId = DISPLAYCONFIG_PATH_CLONE_GROUP_INVALID;
    path.targetInfo.desktopModeInfoIdx = DISPLAYCONFIG_PATH_DESKTOP_IMAGE_IDX_INVALID;
    path.targetInfo.targetModeInfoIdx = has_target ? 1 : DISPLAYCONFIG_PATH_TARGET_MODE_IDX_INVALID;
  } else {
    path.sourceInfo.modeInfoIdx = 0;
    path.targetInfo.modeInfoIdx = has_target ? 1 : DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
  }
  modes.swap(selected);
  return true;
}

bool MatchesOriginal(UINT32 paths, const DISPLAYCONFIG_PATH_INFO* path_data,
                     UINT32 modes, const DISPLAYCONFIG_MODE_INFO* mode_data) {
  Paths current;
  Modes current_modes;
  if (QueryActive(current, current_modes) != ERROR_SUCCESS || current.size() != paths)
    return false;
  return std::all_of(current.begin(), current.end(), [&](const auto& path) {
    const auto* original = std::find_if(path_data, path_data + paths,
        [&](const auto& previous) { return MatchesTarget(path, previous); });
    if (original == path_data + paths || path.targetInfo.rotation != original->targetInfo.rotation ||
        path.targetInfo.scaling != original->targetInfo.scaling) return false;
    const auto* actual = SourceMode(path, current_modes.data(), current_modes.size());
    const auto* previous = SourceMode(*original, mode_data, modes);
    return actual && previous && actual->width == previous->width &&
           actual->height == previous->height && actual->position.x == previous->position.x &&
           actual->position.y == previous->position.y;
  });
}

LONG ApplyOriginal(UINT32 paths, DISPLAYCONFIG_PATH_INFO* path_data,
                   UINT32 modes, DISPLAYCONFIG_MODE_INFO* mode_data) {
  if (MatchesOriginal(paths, path_data, modes, mode_data)) return ERROR_SUCCESS;
  const auto status = SetDisplayConfig(paths, path_data, modes, mode_data, kSetFlags | SDC_APPLY);
  if (status != ERROR_SUCCESS) return status;
  return MatchesOriginal(paths, path_data, modes, mode_data)
      ? ERROR_SUCCESS : ERROR_NOT_READY;
}

bool HasOriginalOutput(const SavedTopology& saved) {
  Paths current;
  Modes modes;
  return QueryActive(current, modes) == ERROR_SUCCESS &&
      std::any_of(current.begin(), current.end(), [&](const auto& path) {
        return std::any_of(saved.paths, saved.paths + saved.path_count, [&](const auto& original) {
          return MatchesTarget(path, original);
        });
      });
}

HANDLE ParseHandle(std::string_view text) {
  uintptr_t value = 0;
  const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
  if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || value == 0)
    return nullptr;
  return reinterpret_cast<HANDLE>(value);
}

}  // namespace

AdaptiveDisplayTopology::~AdaptiveDisplayTopology() {
  // If the owner exits before a normal restore completes, let its helper
  // continue past this object's lifetime.
  if (restore_) SetEvent(restore_);
  CloseRecovery();
}

bool AdaptiveDisplayTopology::SaveOriginal(std::string& error) {
  if (!original_paths_.empty()) return true;
  auto status = QueryActive(original_paths_, original_modes_);
  if (status == ERROR_SUCCESS) {
    status = SetDisplayConfig(static_cast<UINT32>(original_paths_.size()), original_paths_.data(),
        static_cast<UINT32>(original_modes_.size()), original_modes_.data(), kSetFlags | SDC_VALIDATE);
  }
  if (status == ERROR_SUCCESS) return true;
  error = "cannot_save_display_topology:" + std::to_string(status);
  original_paths_.clear();
  original_modes_.clear();
  return false;
}

bool AdaptiveDisplayTopology::StartRecovery(bool release_on_exit, std::string& error) {
  if (recovery_) {
    if (WaitForSingleObject(recovery_, 0) == WAIT_TIMEOUT) return true;
    error = "display_recovery_process_exited";
    return false;
  }
  const auto executable = platform::SiblingExecutablePath(L"crossdesk_session_helper.exe");
  const auto failed = [&] {
    error = "cannot_start_display_recovery:" + std::to_string(GetLastError());
    if (restore_) SetEvent(restore_);
    CloseRecovery();
    return false;
  };
  if (executable.empty()) return failed();

  SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
  CloseWinHandle parent{OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                                    TRUE, GetCurrentProcessId())};
  CloseWinHandle mapping{CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                            0, sizeof(SavedTopology), nullptr)};
  CloseWinHandle ready{CreateEventW(&inherit, TRUE, FALSE, nullptr)};
  restore_ = CreateEventW(&inherit, TRUE, FALSE, nullptr);
  applied_ = CreateEventW(&inherit, TRUE, FALSE, nullptr);
  if (!parent.value || !mapping.value || !ready.value || !restore_ || !applied_) return failed();
  auto* view = static_cast<SavedTopology*>(
      MapViewOfFile(mapping.value, FILE_MAP_WRITE, 0, 0, sizeof(SavedTopology)));
  if (!view) return failed();
  *view = {};
  view->parent_id = GetCurrentProcessId();
  view->release_on_exit = release_on_exit;
  view->path_count = static_cast<UINT32>(original_paths_.size());
  view->mode_count = static_cast<UINT32>(original_modes_.size());
  std::copy(original_paths_.begin(), original_paths_.end(), view->paths);
  std::copy(original_modes_.begin(), original_modes_.end(), view->modes);
  UnmapViewOfFile(view);
  CloseWinHandle read_mapping;
  if (!DuplicateHandle(GetCurrentProcess(), mapping.value, GetCurrentProcess(),
                       &read_mapping.value, FILE_MAP_READ, TRUE, 0)) return failed();

  HANDLE inherited[] = {parent.value, read_mapping.value, ready.value, restore_, applied_};
  std::wstring command = L"\"" + executable.wstring() + L"\" --adaptive-display-restore";
  for (auto handle : inherited)
    command += L" " + std::to_wstring(reinterpret_cast<uintptr_t>(handle));
  SIZE_T bytes = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
  std::vector<unsigned char> storage(bytes);
  STARTUPINFOEXW startup{};
  startup.StartupInfo.cb = sizeof(startup);
  startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
  if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &bytes)) return failed();
  BOOL in_job = FALSE;
  PROCESS_INFORMATION process{};
  DWORD flags = CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT;
  const bool prepared = IsProcessInJob(GetCurrentProcess(), nullptr, &in_job) &&
      UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                inherited, sizeof(inherited), nullptr, nullptr);
  if (in_job) flags |= CREATE_BREAKAWAY_FROM_JOB;
  const bool started = prepared && CreateProcessW(executable.c_str(), command.data(),
      nullptr, nullptr, TRUE, flags, nullptr, executable.parent_path().c_str(),
      &startup.StartupInfo, &process);
  DeleteProcThreadAttributeList(startup.lpAttributeList);
  if (!started) return failed();
  CloseHandle(process.hThread);
  recovery_ = process.hProcess;
  const HANDLE ready_or_exit[] = {ready.value, recovery_};
  if (WaitForMultipleObjects(2, ready_or_exit, FALSE, 2500) == WAIT_OBJECT_0 &&
      WaitForSingleObject(recovery_, 0) == WAIT_TIMEOUT) return true;
  return failed();
}

bool AdaptiveDisplayTopology::UseOnly(const std::wstring& device, bool release_on_exit,
                                      std::string& error) {
  if (original_paths_.empty() || device.empty() || !IsUsbmmiddDisplayDevice(device)) {
    error = "virtual_display_not_found";
    return false;
  }
  Paths paths;
  Modes modes;
  auto status = QueryActive(paths, modes);
  if (status != ERROR_SUCCESS) {
    error = "cannot_read_virtual_display_topology:" + std::to_string(status);
    return false;
  }
  std::optional<DISPLAYCONFIG_PATH_INFO> selected;
  for (const auto& path : paths) {
    if (_wcsicmp(SourceName(path).c_str(), device.c_str()) != 0) continue;
    if (selected) {
      error = "virtual_display_source_is_cloned";
      return false;
    }
    selected = path;
  }
  if (!selected || !MakeSinglePath(*selected, modes)) {
    error = "virtual_display_mode_unavailable";
    return false;
  }
  status = SetDisplayConfig(1, &*selected, static_cast<UINT32>(modes.size()), modes.data(),
                            kSetFlags | SDC_VALIDATE);
  if (status != ERROR_SUCCESS) {
    error = "single_display_validation_failed:" + std::to_string(status);
    return false;
  }
  if (!StartRecovery(release_on_exit, error)) return false;
  if (!SetEvent(applied_)) {
    error = "cannot_arm_display_recovery";
    return false;
  }
  status = SetDisplayConfig(1, &*selected, static_cast<UINT32>(modes.size()), modes.data(),
                            kSetFlags | SDC_APPLY);
  for (int retry = 0; status == ERROR_SUCCESS && retry < 10; ++retry) {
    if (QueryActive(paths, modes) == ERROR_SUCCESS && paths.size() == 1 &&
        MatchesTarget(paths.front(), *selected) &&
        IsUsbmmiddDisplayDevice(SourceName(paths.front()))) {
      const auto* primary = SourceMode(paths.front(), modes.data(), modes.size());
      if (primary && primary->position.x == 0 && primary->position.y == 0) return true;
    }
    Sleep(100);
  }
  error = "single_display_apply_failed:" + std::to_string(status);
  return false;
}

void AdaptiveDisplayTopology::CloseRecovery() {
  if (recovery_) CloseHandle(recovery_);
  if (restore_) CloseHandle(restore_);
  if (applied_) CloseHandle(applied_);
  recovery_ = restore_ = applied_ = nullptr;
}

bool AdaptiveDisplayTopology::Restore(std::string& error) {
  if (original_paths_.empty()) return true;
  if (recovery_) {
    SetEvent(restore_);
    if (WaitForSingleObject(recovery_, kRecoveryWaitMs) != WAIT_OBJECT_0) {
      error = "display_restoration_pending";
      return false;
    }
    DWORD result = ERROR_GEN_FAILURE;
    GetExitCodeProcess(recovery_, &result);
    CloseRecovery();
    if (result != ERROR_SUCCESS) {
      error = "display_restoration_failed:" + std::to_string(result);
      return false;
    }
  } else if (ApplyOriginal(static_cast<UINT32>(original_paths_.size()), original_paths_.data(),
                           static_cast<UINT32>(original_modes_.size()), original_modes_.data()) != ERROR_SUCCESS) {
    error = "display_restoration_failed";
    return false;
  }
  original_paths_.clear();
  original_modes_.clear();
  return true;
}

int RunAdaptiveDisplayRecovery(int argc, char* argv[]) {
  if (argc != 7) return ERROR_INVALID_PARAMETER;
  const HANDLE parent = ParseHandle(argv[2]);
  const HANDLE mapping = ParseHandle(argv[3]);
  const HANDLE ready = ParseHandle(argv[4]);
  const HANDLE restore = ParseHandle(argv[5]);
  const HANDLE applied = ParseHandle(argv[6]);
  if (!parent || !mapping || !ready || !restore || !applied) return ERROR_INVALID_HANDLE;
  auto* view = static_cast<const SavedTopology*>(
      MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, sizeof(SavedTopology)));
  if (!view) return GetLastError();
  auto saved = *view;
  UnmapViewOfFile(view);
  DWORD session = 0, parent_session = 0;
  if (saved.parent_id == 0 || GetProcessId(parent) != saved.parent_id ||
      !ProcessIdToSessionId(GetCurrentProcessId(), &session) ||
      !ProcessIdToSessionId(saved.parent_id, &parent_session) || session != parent_session ||
      !saved.path_count || saved.path_count > kMaxPaths ||
      !saved.mode_count || saved.mode_count > kMaxModes) return ERROR_INVALID_DATA;
  if (!SetEvent(ready)) return GetLastError();
  const HANDLE exit_or_restore[] = {parent, restore};
  const auto request = WaitForMultipleObjects(2, exit_or_restore, FALSE, INFINITE);
  if (request != WAIT_OBJECT_0 && request != WAIT_OBJECT_0 + 1) return GetLastError();
  if (WaitForSingleObject(applied, 0) != WAIT_OBJECT_0) return 0;
  const auto finish = [&] {
    if (WaitForSingleObject(parent, 0) == WAIT_OBJECT_0 && saved.release_on_exit &&
        CountConnectedUsbmmiddMonitors() == 1) {
      std::string error;
      ReleaseUsbmmiddDisplays(1, &error);
    }
    return 0;
  };
  LONG status = ERROR_NOT_READY;
  for (int retry = 0; retry < 120; ++retry) {
    status = ApplyOriginal(saved.path_count, saved.paths, saved.mode_count, saved.modes);
    if (status == ERROR_SUCCESS) return finish();
    // A monitor can have been unplugged while the virtual output was active.
    // Recover the system-saved configuration when the exact layout cannot apply.
    if (retry >= 4 && SetDisplayConfig(0, nullptr, 0, nullptr,
                                     SDC_APPLY | SDC_USE_DATABASE_CURRENT) == ERROR_SUCCESS &&
        HasOriginalOutput(saved)) return finish();
    Sleep(250);
  }
  return status;
}

}  // namespace crossdesk
