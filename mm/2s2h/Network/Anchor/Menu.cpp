#include "Anchor.h"
#include "Lobby.h"

#include <algorithm>
#include <array>

#ifdef ENABLE_MULTIPLAYER

#include <imgui.h>
#include <filesystem>
#include <libultraship/libultraship.h>
#include "2s2h/Network/Diagnostics.h"
extern "C" {
#include "build.h"
}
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
void DrawDiagnostics() {
    using namespace CoopDiagnostics;
    if (!ImGui::CollapsingHeader("Performance diagnostics"))
        return;
    auto& diagnostics = Collector::Instance();
    bool enabled = diagnostics.Enabled();
    if (ImGui::Checkbox("Enable instrumentation", &enabled))
        diagnostics.SetEnabled(enabled);
    ImGui::TextWrapped("Rendering, game simulation and 20 Hz presence are measured separately. Local CPU times are not "
                       "network latency.");
    if (!diagnostics.Benchmarking()) {
        if (ImGui::Button("Start benchmark")) {
            diagnostics.Start((std::filesystem::path(Ship::Context::GetAppDirectoryPath()) / "benchmarks").string(),
                              gBuildVersion, gGitCommitHash);
        }
    } else if (ImGui::Button("Stop benchmark"))
        diagnostics.Stop();
    ImGui::SameLine();
    if (ImGui::Button("Reset statistics"))
        diagnostics.Reset();
    ImGui::TextWrapped("%s", diagnostics.Status().c_str());
    if (!diagnostics.Path().empty())
        ImGui::TextWrapped("CSV: %s", diagnostics.Path().c_str());
    ImGui::TextWrapped(
        "Reset or disabling closes an active benchmark. Start begins a new CSV. Samples update once per second.");
    const auto& s = diagnostics.Latest();
    auto rate = [&](Counter c) { return s.window > 0 ? s.counters[static_cast<size_t>(c)] / s.window : 0.0; };
    auto count = [&](Counter c) { return static_cast<unsigned long long>(s.counters[static_cast<size_t>(c)]); };
    ImGui::Text("Render: %.1f FPS | simulation: %.1f Hz | player: %.1f Hz", rate(Counter::RenderFrames),
                rate(Counter::SimulationTicks), rate(Counter::PlayerTicks));
    ImGui::Text("Frametime ms: mean %.2f | p50 %.2f | p95 %.2f | p99 %.2f | max %.2f", s.frameMean, s.frameP50,
                s.frameP95, s.frameP99, s.frameMax);
    ImGui::Text("Over budget (window): render %llu | simulation %llu", count(Counter::RenderOverBudget),
                count(Counter::SimulationOverBudget));
    ImGui::Text("Members %u | same scene %u | same room %u | eligible %u", s.world.members, s.world.sameScene,
                s.world.sameRoom, s.world.eligible);
    ImGui::Text("Remote actors %u | drawn last tick %u | all actors %u | scene %d / room %d", s.world.remoteActors,
                s.world.drawnActors, s.world.totalActors, s.world.scene, s.world.room);
    ImGui::Text("Presence /s: generated %.1f | queued %.1f | sent %.1f | received %.1f | applied %.1f",
                rate(Counter::PresenceGenerated), rate(Counter::PresenceQueued), rate(Counter::SentPresence),
                rate(Counter::ReceivedPresence), rate(Counter::PresenceApplied));
    ImGui::Text("Reliable /s: queued %.1f | sent %.1f | received %.1f", rate(Counter::ReliableQueued),
                rate(Counter::SentReliable), rate(Counter::ReceivedReliable));
    ImGui::Text("All messages /s: sent %.1f | received %.1f | bytes /s: sent %.0f | received %.0f",
                rate(Counter::SentPresence) + rate(Counter::SentReliable),
                rate(Counter::ReceivedPresence) + rate(Counter::ReceivedReliable), rate(Counter::BytesSent),
                rate(Counter::BytesReceived));
    for (size_t i = 0; i < 2; ++i) {
        ImGui::Text("%s queue: %llu | peak %llu | oldest %.2f ms (-1 = unknown)", i ? "Outgoing" : "Incoming",
                    static_cast<unsigned long long>(s.queueDepth[i]), static_cast<unsigned long long>(s.queuePeak[i]),
                    s.queueAgeMs[i]);
    }
    const char* labels[] = { "Multiplayer loop", "Binary encode", "Binary decode", "Apply presence",
                             "Refresh actors",   "Remote update", "Remote draw" };
    for (size_t i = 0; i < TimerCount; ++i) {
        ImGui::Text("%s: %.3f ms/window | %.2f us/call", labels[i], s.timerNs[i] / 1e6,
                    s.timerCalls[i] ? s.timerNs[i] / (1000.0 * s.timerCalls[i]) : 0.0);
    }
    ImGui::Text("Remote actors (window): created %llu | destroyed %llu | spawn failed %llu",
                count(Counter::RemoteCreated), count(Counter::RemoteDestroyed), count(Counter::RemoteSpawnFailed));
    ImGui::Text("All actors (window): initialized %llu | deleted %llu", count(Counter::ActorsCreated),
                count(Counter::ActorsDestroyed));
    ImGui::Text("Errors (window): network %llu | decode/apply %llu | export rows dropped %llu",
                count(Counter::NetworkErrors), count(Counter::DecodeErrors),
                static_cast<unsigned long long>(s.exportDropped));
}

struct BrowserView {
    CoopLobby::Browser lobby;
    CoopTransport::Endpoint game, http;
    std::vector<CoopLobby::Room> rooms;
    CoopTransport::Clock::time_point nextRefresh{};
    std::string roomId, roomName, invitation, error, listingError;
    std::array<char, CoopWire::MaxName + 1> newName{};
    std::array<char, 33> code{};
    ImGuiTextFilter filter;
    bool privateRoom = false;
    bool joinedPrivate = false;
    bool drawn = false;
    bool open = false;

    void Submit(CoopLobby::Request request) {
        request.endpoint = http;
        lobby.Submit(std::move(request));
    }

    void Close() {
        if (open) {
            lobby.Cancel();
            open = false;
            nextRefresh = {};
        }
    }
};

BrowserView& GetBrowserView() {
    static BrowserView view;
    return view;
}

void DrawCoopMenu(WidgetInfo&) {
    using namespace CoopLobby;
    auto& view = GetBrowserView();
    view.drawn = view.open = true;
    Anchor* anchor = Anchor::Instance;
    bool active = anchor->isEnabled;

    ImGui::BeginDisabled(active);
    UIWidgets::CVarInputString("Anchor host", "gNetwork.Anchor.Host");
    int port = CVarGetInteger("gNetwork.Anchor.Port", 43383);
    if (ImGui::InputInt("Game port", &port)) {
        CVarSetInteger("gNetwork.Anchor.Port", std::clamp(port, 1, 65535));
        CVarSave();
    }
    int lobbyPort = CVarGetInteger("gNetwork.Anchor.LobbyPort", 43385);
    if (ImGui::InputInt("Lobby port", &lobbyPort)) {
        CVarSetInteger("gNetwork.Anchor.LobbyPort", std::clamp(lobbyPort, 1, 65535));
        CVarSave();
    }
    bool local = CVarGetInteger("gNetwork.Anchor.LocalPlaintext", 0) != 0;
    if (ImGui::Checkbox("Local plaintext (loopback only)", &local)) {
        CVarSetInteger("gNetwork.Anchor.LocalPlaintext", local);
        CVarSave();
    }
    UIWidgets::CVarInputString("Player name", "gNetwork.Anchor.Name");
    ImGui::EndDisabled();

    const std::string host = CVarGetString("gNetwork.Anchor.Host", "127.0.0.1");
    const CoopTransport::Endpoint game{ host, static_cast<uint16_t>(std::clamp(port, 1, 65535)), local };
    const CoopTransport::Endpoint http{ host, static_cast<uint16_t>(std::clamp(lobbyPort, 1, 65535)), local };
    if (view.game != game || view.http != http) {
        view.lobby.Cancel();
        view.game = game;
        view.http = http;
        view.rooms.clear();
        view.error.clear();
        view.listingError.clear();
        view.nextRefresh = {};
    }

    if (auto result = view.lobby.Take()) {
        if (result->action == Action::List) {
            view.listingError = std::move(result->error);
            if (view.listingError.empty()) {
                view.rooms = std::move(result->rooms);
            }
        } else if (!result->error.empty()) {
            view.error = std::move(result->error);
        } else if (result->action == Action::Rotate && anchor->isConnected && result->room.id == view.roomId) {
            view.invitation = std::move(result->invite);
        } else if (result->action != Action::Rotate && !active) {
            if (anchor->JoinRoom(view.game, result->grant)) {
                view.roomId = std::move(result->room.id);
                view.roomName = std::move(result->room.name);
                view.invitation = std::move(result->invite);
                view.joinedPrivate = !view.invitation.empty() || result->action == Action::Invite;
                view.error.clear();
                active = true;
            } else {
                view.error = "Could not start the Anchor connection. Check the game endpoint.";
            }
        }
    }

    ImGui::TextWrapped("%s", anchor->Status().c_str());
    if (active) {
        if (ImGui::Button("Disconnect")) {
            view.lobby.Cancel();
            anchor->DisableRoom();
            view.roomId.clear();
            view.roomName.clear();
            view.invitation.clear();
            view.error.clear();
            view.nextRefresh = {};
        }
        if (!view.roomName.empty()) {
            ImGui::TextUnformatted(view.roomName.c_str());
        }
        if (anchor->isConnected) {
            ImGui::Text("Players: %u", anchor->GetOnlineMemberCount());
            const int countdown = anchor->GetCycleCountdownSeconds();
            if (countdown > 0) {
                ImGui::Text("Song of Time reset in %d", countdown);
            }
            if (!view.invitation.empty()) {
                ImGui::Text("Invitation: %s", view.invitation.c_str());
                ImGui::SameLine();
                if (ImGui::Button("Copy code")) {
                    ImGui::SetClipboardText(view.invitation.c_str());
                }
            }
            if (view.joinedPrivate && anchor->IsRoomOwner()) {
                ImGui::BeginDisabled(view.lobby.Pending());
                if (ImGui::Button("Rotate code")) {
                    Request request(Action::Rotate);
                    request.value = view.roomId;
                    request.credential = anchor->SessionCredential();
                    view.error.clear();
                    view.Submit(std::move(request));
                }
                ImGui::EndDisabled();
            }
        }
    } else {
        const auto now = CoopTransport::Clock::now();
        const bool pending = view.lobby.Pending();
        ImGui::Separator();
        ImGui::BeginDisabled(pending);
        const bool refresh = ImGui::Button("Refresh rooms");
        ImGui::EndDisabled();
        if (!pending && (refresh || now >= view.nextRefresh)) {
            if (refresh) {
                view.error.clear();
            }
            view.Submit(Request(Action::List));
            view.nextRefresh = now + std::chrono::seconds(5);
        }
        ImGui::SameLine();
        view.filter.Draw("Filter rooms");
        if (ImGui::BeginChild("AnchorPublicRooms", ImVec2(0, ImGui::GetTextLineHeightWithSpacing() * 5), true)) {
            if (view.rooms.empty()) {
                ImGui::TextUnformatted(view.lobby.Pending() ? "Loading public rooms..." : "No public rooms");
            }
            for (const auto& room : view.rooms) {
                if (!view.filter.PassFilter(room.name.c_str())) {
                    continue;
                }
                ImGui::PushID(room.id.c_str());
                ImGui::TextUnformatted(room.name.c_str());
                ImGui::SameLine();
                ImGui::Text("%d / %d", room.players, room.capacity);
                ImGui::SameLine();
                ImGui::BeginDisabled(view.lobby.Pending() || room.players >= room.capacity);
                if (ImGui::SmallButton("Join")) {
                    Request request(Action::Join);
                    request.value = room.id;
                    view.error.clear();
                    view.Submit(std::move(request));
                }
                ImGui::EndDisabled();
                ImGui::PopID();
            }
        }
        ImGui::EndChild();

        ImGui::InputText("Invitation code", view.code.data(), view.code.size());
        ImGui::BeginDisabled(view.lobby.Pending() || view.code.front() == '\0');
        if (ImGui::Button("Join with code")) {
            Request request(Action::Invite);
            request.value = view.code.data();
            view.error.clear();
            view.Submit(std::move(request));
        }
        ImGui::EndDisabled();

        ImGui::InputText("Room name", view.newName.data(), view.newName.size());
        ImGui::Checkbox("Private room", &view.privateRoom);
        ImGui::BeginDisabled(view.lobby.Pending() || view.newName.front() == '\0');
        if (ImGui::Button("Create and join")) {
            Request request(Action::Create);
            request.value = view.newName.data();
            request.privateRoom = view.privateRoom;
            view.error.clear();
            view.Submit(std::move(request));
        }
        ImGui::EndDisabled();
    }
    if (!view.error.empty()) {
        ImGui::TextWrapped("%s", view.error.c_str());
    } else if (!active && !view.listingError.empty()) {
        ImGui::TextWrapped("%s", view.listingError.c_str());
    }
    ImGui::Separator();
    DrawDiagnostics();
    ImGui::TextWrapped("The timeline owner controls the shared clock. A group Song of Time reset runs the normal "
                       "cycle save on each game. Items, quest flags, combat and collision stay local.");
}

void RegisterCoopMenu() {
    if (std::string(CVarGetString("gNetwork.Anchor.Host", "")).empty()) {
        CVarSetString("gNetwork.Anchor.Host", "127.0.0.1");
    }
    if (CVarGetInteger("gNetwork.Anchor.Port", 0) == 0) {
        CVarSetInteger("gNetwork.Anchor.Port", 43383);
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
} // namespace

void CoopMenu_EndFrame() {
    auto& view = GetBrowserView();
    if (!view.drawn) {
        view.Close();
    }
    view.drawn = false;
}

void CoopMenu_CloseBrowser() {
    GetBrowserView().Close();
}

#endif // ENABLE_MULTIPLAYER
