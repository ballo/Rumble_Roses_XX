// Rumble_Roses_XX - ReXGlue Recompiled Project

#include <optional>
#include <string>

#include <rex/app/title_app.h>
#include <rex/filesystem/file_system.h>
#include <rex/logging/log_category.h>
#include <rex/result.h>

#include "generated/default/Rumble_Roses_XX_init.h"

class RumbleRosesXxApp : public rex::app::TitleApp {
 public:
  RumbleRosesXxApp() : TitleApp("Rumble_Roses_XX", kPPCImageConfig) {}

 protected:
  // The game loads assets through its internal "CACHE:" volume (for example
  // CACHE:\PAC\MISC.PAC and CACHE:\PAC\ED). The standard ReX mount table only
  // provides the "game:", "d:" and "update:" links plus \Device\Harddisk0, so
  // those opens fail and a loading task later runs with an uninitialized
  // stream descriptor, crashing on the guest read of 0x1A4 in sub_822FD910.
  // Map "CACHE:" onto the same partition as "game:". Runs on every launch,
  // after TitleRuntime::Load has installed the standard mounts.
  [[nodiscard]] rex::Result<void> OnTitleLaunch(rex::kernel::TitleRuntime& title) override {
    auto& file_system = title.GetFileSystem();
    const std::string game_partition =
        file_system.FindLink("game:").value_or("\\Device\\Harddisk0\\Partition1");
    if (auto linked = file_system.Link("CACHE:", game_partition); !linked) {
      REXSYS_WARN("failed to link 'CACHE:' to '{}': {}", game_partition,
                  linked.error().GetDescription());
    } else {
      REXSYS_INFO("linked 'CACHE:' to '{}'", game_partition);
    }
    return rex::Ok();
  }
};

REX_TITLE_APP(RumbleRosesXxApp)