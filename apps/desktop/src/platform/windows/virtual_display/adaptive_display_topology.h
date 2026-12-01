#ifndef CROSSDESK_ADAPTIVE_DISPLAY_TOPOLOGY_H_
#define CROSSDESK_ADAPTIVE_DISPLAY_TOPOLOGY_H_

#include <windows.h>

#include <string>
#include <vector>

namespace crossdesk {

inline constexpr char kRestoreAdaptiveDisplayArgument[] = "--adaptive-display-restore";

// The snapshot and recovery process belong to one capture session.
class AdaptiveDisplayTopology {
 public:
  AdaptiveDisplayTopology() = default;
  ~AdaptiveDisplayTopology();
  AdaptiveDisplayTopology(const AdaptiveDisplayTopology&) = delete;
  AdaptiveDisplayTopology& operator=(const AdaptiveDisplayTopology&) = delete;

  bool SaveOriginal(std::string& error);
  bool UseOnly(const std::wstring& device, bool release_on_exit, std::string& error);
  bool Restore(std::string& error);

 private:
  bool StartRecovery(bool release_on_exit, std::string& error);
  void CloseRecovery();

  std::vector<DISPLAYCONFIG_PATH_INFO> original_paths_;
  std::vector<DISPLAYCONFIG_MODE_INFO> original_modes_;
  HANDLE recovery_ = nullptr;
  HANDLE restore_ = nullptr;
  HANDLE applied_ = nullptr;
};

// Only inherited process/event/mapping handles are accepted. No file paths or
// display modes are read from arguments or a named IPC endpoint.
int RunAdaptiveDisplayRecovery(int argc, char* argv[]);

}  // namespace crossdesk

#endif  // CROSSDESK_ADAPTIVE_DISPLAY_TOPOLOGY_H_
