#include "PCH.h"

#include "LootToHand.h"

#include <ROCK/Client.h>
#include <ROCK/Grab.h>
#include <ROCK/Input.h>

#include <array>

namespace rock_loot_to_hand
{
    namespace
    {
        namespace api = rock::api;

        constexpr std::uint32_t kPlayerFormId = 0x14;
        // Quick loot takes one item per press and two hands can take two; a
        // burst beyond this stays in the inventory.
        constexpr std::size_t kQueueCapacity = 4;

        struct Take
        {
            std::uint32_t baseFormId{ 0 };
            std::uint16_t uniqueId{ 0 };
            api::Hand pointingHand{ api::Hand::None };
        };

        struct PendingGrab
        {
            std::uint64_t command{ 0 };
            std::uint32_t baseFormId{ 0 };
        };

        // The plugin's single runtime: one ROCK owner, one sink, one queue.
        // Main thread only (see LootToHand.h).
        struct Runtime
        {
            api::Client client;
            const api::core::Api* core{};
            const api::grab::Api* grab{};
            const api::input::Api* input{};
            std::uint64_t frameCallback{ 0 };
            bool sinkRegistered{ false };
            bool bindFailureReported{ false };
            std::array<Take, kQueueCapacity> queue{};
            std::size_t queued{ 0 };
            std::array<PendingGrab, 2> pending{}; // [0] right, [1] left
        };

        Runtime s_runtime;

        [[nodiscard]] constexpr std::size_t handIndex(const api::Hand hand) noexcept
        {
            return hand == api::Hand::Left ? 1u : 0u;
        }

        [[nodiscard]] constexpr api::Hand otherHand(const api::Hand hand) noexcept
        {
            return hand == api::Hand::Left ? api::Hand::Right : api::Hand::Left;
        }

        [[nodiscard]] constexpr const char* handName(const api::Hand hand) noexcept
        {
            return hand == api::Hand::Left ? "left" : "right";
        }

        [[nodiscard]] bool bound() noexcept
        {
            return s_runtime.frameCallback != 0;
        }

        // ROCK's own equip and grab refuse such a hand: it holds, pulls or
        // catches something, carries a weapon, or is latched to a surface.
        [[nodiscard]] bool handFree(const api::Hand hand) noexcept
        {
            api::grab::HandInteractionState state{};
            if (s_runtime.grab->getHandInteractionState(s_runtime.client.owner(), hand, &state) != api::Status::Ok) {
                return false;
            }
            using Flag = api::grab::HandInteractionFlag;
            using Phase = api::grab::HandInteractionPhase;
            constexpr auto occupied = static_cast<std::uint32_t>(Flag::LooseObject) |
                static_cast<std::uint32_t>(Flag::LooseWeapon) | static_cast<std::uint32_t>(Flag::FiringGrip) |
                static_cast<std::uint32_t>(Flag::PartGrip) | static_cast<std::uint32_t>(Flag::PartCarry) |
                static_cast<std::uint32_t>(Flag::TouchGrab) | static_cast<std::uint32_t>(Flag::FixedSurfaceLatch) |
                static_cast<std::uint32_t>(Flag::GlobalSurfaceLatch) |
                static_cast<std::uint32_t>(Flag::NativeWeaponCarry) |
                static_cast<std::uint32_t>(Flag::RockGripActive) |
                static_cast<std::uint32_t>(Flag::TransitionSuppressed);
            return (state.flags & static_cast<std::uint32_t>(Flag::Valid)) != 0 && (state.flags & occupied) == 0 &&
                state.heldBodyCount == 0 &&
                (state.phase == Phase::Idle || state.phase == Phase::Touching || state.phase == Phase::Selecting);
        }

        void pollPendingGrabs() noexcept
        {
            for (const auto hand : { api::Hand::Right, api::Hand::Left }) {
                auto& pending = s_runtime.pending[handIndex(hand)];
                if (!pending.command) {
                    continue;
                }
                api::grab::InteractionCommandResult result{};
                const auto status =
                    s_runtime.grab->getInteractionCommandResult(s_runtime.client.owner(), pending.command, &result);
                if (status == api::Status::Ok && result.state == api::grab::InteractionCommandState::Queued) {
                    continue;
                }
                if (status != api::Status::Ok) {
                    spdlog::warn("Take of {:08X} into the {} hand: command {} no longer known to ROCK (status {})",
                        pending.baseFormId, handName(hand), pending.command, static_cast<std::uint32_t>(status));
                } else if (result.state == api::grab::InteractionCommandState::Succeeded) {
                    spdlog::info("Took {:08X} into the {} hand (reference {:08X})", pending.baseFormId,
                        handName(hand), result.targetFormId);
                } else {
                    spdlog::info("Take of {:08X} into the {} hand ended state={} failure={}; the item stays in the "
                                 "inventory",
                        pending.baseFormId, handName(hand), static_cast<std::uint32_t>(result.state),
                        static_cast<std::uint32_t>(result.failure));
                }
                pending = {};
            }
        }

        void submitQueuedTakes(const api::core::Snapshot& snapshot) noexcept
        {
            std::array<bool, 2> claimed{ s_runtime.pending[0].command != 0, s_runtime.pending[1].command != 0 };
            for (std::size_t i = 0; i < s_runtime.queued; ++i) {
                const auto& take = s_runtime.queue[i];
                api::Hand hand = api::Hand::None;
                for (const auto candidate : { take.pointingHand, otherHand(take.pointingHand) }) {
                    if (!claimed[handIndex(candidate)] && handFree(candidate)) {
                        hand = candidate;
                        break;
                    }
                }
                if (hand == api::Hand::None) {
                    spdlog::info("No free hand for {:08X}; it stays in the inventory", take.baseFormId);
                    continue;
                }
                api::grab::InventoryItemGrabRequest request{};
                request.hand = hand;
                request.baseFormId = take.baseFormId;
                request.uniqueId = take.uniqueId;
                request.worldGeneration = snapshot.sample.worldGeneration;
                request.skeletonGeneration = snapshot.sample.skeletonGeneration;
                request.providerGeneration = snapshot.sample.providerGeneration;
                std::uint64_t command = 0;
                const auto status =
                    s_runtime.grab->requestInventoryItemGrab(s_runtime.client.owner(), &request, &command);
                if (status != api::Status::RequestQueued && status != api::Status::Ok) {
                    spdlog::warn("ROCK refused the take of {:08X} into the {} hand (status {}); it stays in the "
                                 "inventory",
                        take.baseFormId, handName(hand), static_cast<std::uint32_t>(status));
                    continue;
                }
                claimed[handIndex(hand)] = true;
                s_runtime.pending[handIndex(hand)] = { command, take.baseFormId };
                spdlog::info("Taking {:08X} (uniqueID {}) into the {} hand, command {}", take.baseFormId,
                    take.uniqueId, handName(hand), command);
            }
            s_runtime.queued = 0;
        }

        void ROCK_CALL onRockFrame(const api::core::Snapshot* snapshot, void*)
        {
            try {
                if (!snapshot || !bound()) {
                    return;
                }
                pollPendingGrabs();
                // A menu or a world transition keeps the queue for the next
                // gameplay frame; ROCK's generation guards refuse stale takes.
                if (!s_runtime.queued || !snapshot->providerReady || !snapshot->frikSkeletonReady ||
                    snapshot->menuBlocking || snapshot->configBlocking) {
                    return;
                }
                submitQueuedTakes(*snapshot);
            } catch (...) {
                s_runtime.queued = 0;
            }
        }

        void onContainerChanged(const RE::TESContainerChangedEvent& event)
        {
            const bool takenByPlayer = event.baseObjectFormID != 0 && event.itemCount > 0 &&
                event.oldContainerFormID != 0 && event.oldContainerFormID != kPlayerFormId &&
                event.newContainerFormID == kPlayerFormId;
            if (!bound() || !takenByPlayer) {
                return;
            }
            auto* ui = RE::UI::GetSingleton();
            if (!ui || ui->GetMenuOpen(RE::BSFixedString("ContainerMenu")) ||
                ui->GetMenuOpen(RE::BSFixedString("BarterMenu"))) {
                return;
            }
            const auto owner = s_runtime.client.owner();
            std::uint32_t rightTarget = 0;
            std::uint32_t leftTarget = 0;
            const auto rightStatus = s_runtime.input->getWandPickReference(owner, api::Hand::Right, &rightTarget);
            const auto leftStatus = s_runtime.input->getWandPickReference(owner, api::Hand::Left, &leftTarget);
            if (rightStatus != api::Status::Ok || leftStatus != api::Status::Ok) {
                // WrongThread: a script transfer, never a quick-loot take.
                return;
            }
            const bool right = rightTarget == event.oldContainerFormID;
            const bool left = leftTarget == event.oldContainerFormID;
            // Takes are rare (one per press); one line each shows the decision.
            spdlog::info("Take {:08X} x{} from {:08X} uniqueID={} rightWand={:08X} leftWand={:08X} admitted={}",
                event.baseObjectFormID, event.itemCount, event.oldContainerFormID, event.uniqueID, rightTarget,
                leftTarget, right || left);
            if (!right && !left) {
                return;
            }
            if (s_runtime.queued == s_runtime.queue.size()) {
                spdlog::info("Take queue full; {:08X} stays in the inventory", event.baseObjectFormID);
                return;
            }
            s_runtime.queue[s_runtime.queued++] = { event.baseObjectFormID, event.uniqueID,
                right ? api::Hand::Right : api::Hand::Left };
        }

        class ContainerChangedSink final : public RE::BSTEventSink<RE::TESContainerChangedEvent>
        {
        public:
            RE::BSEventNotifyControl ProcessEvent(const RE::TESContainerChangedEvent& event,
                RE::BSTEventSource<RE::TESContainerChangedEvent>*) override
            {
                try {
                    onContainerChanged(event);
                } catch (...) {
                    spdlog::error("Container event handling failed");
                }
                return RE::BSEventNotifyControl::kContinue;
            }
        };

        ContainerChangedSink s_sink;

        void reportBindFailure(const char* what, const api::Status status) noexcept
        {
            if (s_runtime.bindFailureReported) {
                return;
            }
            s_runtime.bindFailureReported = true;
            spdlog::error("Loot to Hand stays off: {} (status {}). It needs ROCK with Grab 2.1 and Input 2.1.", what,
                static_cast<std::uint32_t>(status));
        }

        void bindRock() noexcept
        {
            if (bound()) {
                return;
            }
            const auto module = ::GetModuleHandleW(L"ROCK.dll");
            if (!module) {
                reportBindFailure("ROCK.dll is not loaded", api::Status::NotReady);
                return;
            }
            const auto query =
                reinterpret_cast<api::QueryInterfaceV1>(::GetProcAddress(module, api::kQueryExportName));
            if (!query) {
                reportBindFailure("ROCK.dll has no provider API export", api::Status::UnknownInterface);
                return;
            }
            auto status = s_runtime.client.owner() ? api::Status::Ok
                                                   : s_runtime.client.connect(query, "ROCK_Loot_To_Hand");
            constexpr auto bits = [](auto... values) { return (static_cast<std::uint32_t>(values) | ...); };
            if (status == api::Status::Ok) {
                status = s_runtime.client.acquire(
                    bits(api::core::Permission::Read, api::core::Permission::Callbacks), s_runtime.core);
            }
            if (status == api::Status::Ok) {
                status = s_runtime.client.acquire(
                    bits(api::grab::Permission::Read, api::grab::Permission::Write), s_runtime.grab);
            }
            if (status == api::Status::Ok) {
                status = s_runtime.client.acquire(bits(api::input::Permission::Read), s_runtime.input);
            }
            if (status == api::Status::Ok) {
                status = s_runtime.core->registerFrameCallback(
                    s_runtime.client.owner(), &onRockFrame, nullptr, &s_runtime.frameCallback);
            }
            if (status != api::Status::Ok) {
                s_runtime.frameCallback = 0;
                static_cast<void>(s_runtime.client.close());
                s_runtime.core = nullptr;
                s_runtime.grab = nullptr;
                s_runtime.input = nullptr;
                reportBindFailure("ROCK refused the binding", status);
                return;
            }
            spdlog::info("Bound ROCK Core 2.0, Grab 2.1 and Input 2.1");
        }

        void registerSink() noexcept
        {
            if (s_runtime.sinkRegistered) {
                return;
            }
            auto* source = RE::TESContainerChangedEvent::GetEventSource();
            if (!source) {
                spdlog::error("Container-changed event source unavailable; retried at the next session start");
                return;
            }
            source->RegisterSink(&s_sink);
            s_runtime.sinkRegistered = true;
            spdlog::info("Registered the container-changed sink");
        }
    }

    void start() noexcept
    {
        try {
            registerSink();
            bindRock();
        } catch (...) {
            spdlog::error("Loot to Hand start failed");
        }
    }

    void reset() noexcept
    {
        s_runtime.queued = 0;
        s_runtime.pending = {};
    }
}
