#include "Anchor.h"

#ifdef ENABLE_MULTIPLAYER

#include <imgui.h>
#include <libultraship/bridge/consolevariablebridge.h>

#include "2s2h/BenGui/BenGui.hpp"
#include "2s2h/BenGui/BenMenu.h"
#include "2s2h/BenGui/MenuTypes.h"
#include "2s2h/BenGui/UIWidgets.hpp"
#include "2s2h/ShipInit.hpp"

namespace BenGui {
extern std::shared_ptr<BenMenu> mBenMenu;
}

namespace {
void DrawCoopMenu(WidgetInfo&) {
    ImGui::TextWrapped("Join an Anchor room to see other players in your current scene and room. Each player keeps their own save and inventory.");
    ImGui::Spacing();
    UIWidgets::CVarInputString("Relay host", "gNetwork.Anchor.Host");

    int port = CVarGetInteger("gNetwork.Anchor.Port", 43383);
    if (ImGui::InputInt("Relay port", &port)) {
        CVarSetInteger("gNetwork.Anchor.Port", port < 1 ? 1 : (port > 65535 ? 65535 : port));
    }
    UIWidgets::CVarInputString("Room ID", "gNetwork.Anchor.RoomId");
    UIWidgets::CVarInputString("Player name", "gNetwork.Anchor.Name");
    UIWidgets::CVarCheckbox("Autonomous wandering", "gNetwork.Anchor.AutoWalk",
                            UIWidgets::CheckboxOptions()
                                .DefaultValue(true)
                                .Tooltip("Have Link walk around smoothly within this scene while co-op is connected."));

    Anchor* anchor = Anchor::Instance;
    ImGui::Spacing();
    if (!anchor->isEnabled) {
        if (ImGui::Button("Connect to room")) {
            anchor->EnableRoom();
        }
    } else if (ImGui::Button("Disconnect")) {
        anchor->DisableRoom();
    }

    ImGui::SameLine();
    ImGui::TextUnformatted(anchor->GetStatus().c_str());

    if (anchor->isConnected) {
        ImGui::Text("Members: %u / 100", anchor->GetOnlineMemberCount());
        ImGui::Text("Visible players: up to 16 in your current room");
        if (anchor->GetCycleCountdownSeconds() > 0) {
            ImGui::Text("Group Song of Time reset in %d...", anchor->GetCycleCountdownSeconds());
        }
    }

    ImGui::Separator();
    ImGui::TextWrapped("The room owner controls the shared clock. Playing the Song of Time requests a group reset; all clients apply the game’s normal local cycle save when the countdown ends.");
    ImGui::TextWrapped("Late joiners are moved near the room owner. Items, quest flags, combat and collision remain local to each player.");
}

void RegisterCoopMenu() {
    const std::string relayHost = CVarGetString("gNetwork.Anchor.Host", "");
    if (relayHost.empty() || relayHost == "anchor.hm64.org") {
        CVarSetString("gNetwork.Anchor.Host", "192.168.1.24");
    }
    if (CVarGetInteger("gNetwork.Anchor.Port", 0) == 0) {
        CVarSetInteger("gNetwork.Anchor.Port", 43383);
    }
    if (std::string(CVarGetString("gNetwork.Anchor.RoomId", "")).empty()) {
        CVarSetString("gNetwork.Anchor.RoomId", "carotte");
    }
    if (std::string(CVarGetString("gNetwork.Anchor.Name", "")).empty()) {
        CVarSetString("gNetwork.Anchor.Name", "Player");
    }
    BenGui::mBenMenu->AddMenuEntry("Network", "gSettings.Menu.NetworkSidebarSection");
    BenGui::mBenMenu->AddSidebarEntry("Network", "Co-op", 1);
    WidgetPath path = { "Network", "Co-op", SECTION_COLUMN_1 };
    BenGui::mBenMenu->AddWidget(path, "Anchor Co-op", WIDGET_CUSTOM).CustomFunction(DrawCoopMenu);
}

static RegisterMenuInitFunc menuInitFunc(RegisterCoopMenu);
}

#endif // ENABLE_MULTIPLAYER
