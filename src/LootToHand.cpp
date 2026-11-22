#include "PCH.h"

#include "LootToHand.h"

#include <ROCK/Client.h>
#include <ROCK/Collision.h>
#include <ROCK/Grab.h>
#include <ROCK/Input.h>
#include <ROCK/Weapon.h>

#include <array>
#include <cmath>
#include <optional>

namespace rock_loot_to_hand
{
    namespace
    {
        namespace api = rock::api;

        constexpr std::uint32_t kPlayerFormId = 0x14;
        // Quick loot takes one item per press and two hands can take two; a
        // burst beyond this stays in the inventory.
        constexpr std::size_t kQueueCapacity = 4;
        // Held apparel pressed against the body this long is worn.
        constexpr float kWearPressSeconds = 2.0f;
        // Where apparel is pressed to be worn: the torso, neck and head, and
        // the shoulders; never the arms or hands.
        constexpr std::uint32_t kWearZoneMask = [] {
            using Zone = api::collision::BodyZoneKind;
            std::uint32_t mask = 0;
            for (const auto zone : { Zone::Pelvis, Zone::SpineLower, Zone::SpineUpper, Zone::Chest, Zone::NeckHead,
                     Zone::LeftShoulder, Zone::RightShoulder }) {
                mask |= 1u << static_cast<std::uint32_t>(zone);
            }
            return mask;
        }();

        struct Take
        {
            std::uint32_t baseFormId{ 0 };
            std::uint16_t uniqueId{ 0 };
            api::Hand pointingHand{ api::Hand::None };
            // A weapon ROCK equips (anything but grenades and mines): it is
            // equipped into the hand instead of held there.
            bool weapon{ false };
        };

        // A hand's delivery of one take: Stashing puts the item the addon
        // placed earlier into the inventory, AwaitingGrab submits the take
        // once the hand is free, Grabbing waits for ROCK's inventory grab and
        // Equipping for ROCK's inventory equip. WearStashing puts held
        // apparel pressed against the body into the inventory to be worn.
        enum class Delivery : std::uint8_t
        {
            Idle,
            Stashing,
            AwaitingGrab,
            Grabbing,
            Equipping,
            WearStashing,
        };

        // Held apparel being pressed against the body. Only consecutive
        // gameplay publications of the same grab count.
        struct WearPress
        {
            std::uint32_t reference{ 0 };
            std::uint64_t gripSequence{ 0 };
            std::uint64_t lastFrame{ 0 };
            float seconds{ 0.0f };
            // The reference's base is playable apparel; resolved once per grab.
            bool apparel{ false };
        };

        // The apparel on its way from the hand to the body: its base and the
        // instance data its stack will carry, held so the pointer stays
        // unique until the equip.
        struct WearItem
        {
            RE::TESObjectARMO* armor{ nullptr };
            RE::BSTSmartPointer<RE::TBO_InstanceData> instance{};
        };

        struct HandSlot
        {
            // The reference the addon last put in this hand. It is the hand's
            // loot only while the hand still holds exactly it, loose.
            std::uint32_t lootReference{ 0 };
            Delivery delivery{ Delivery::Idle };
            std::uint64_t command{ 0 };
            Take take{};
            WearPress press{};
            WearItem wear{};
        };

        enum class HandUse : std::uint8_t
        {
            Busy,
            Free,
            HoldsLoot,
            // ROCK's one publication after a hand lets go; Idle follows.
            Releasing,
        };

        // The plugin's single runtime: one ROCK owner, one sink, one queue.
        // Main thread only (see LootToHand.h).
        struct Runtime
        {
            api::Client client;
            const api::core::Api* core{};
            const api::grab::Api* grab{};
            const api::input::Api* input{};
            const api::weapon::Api* weapon{};
            std::uint64_t frameCallback{ 0 };
            bool sinkRegistered{ false };
            bool bindFailureReported{ false };
            std::array<Take, kQueueCapacity> queue{};
            std::size_t queued{ 0 };
            std::array<HandSlot, 2> hands{}; // [0] right, [1] left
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

        // Free: ROCK's own equip and grab would accept the hand. HoldsLoot:
        // the hand holds, loose, exactly the reference the addon put there.
        // Anything else (a weapon grip or carry, another held object, a pull,
        // a surface latch, an equip transition) is Busy and never touched.
        [[nodiscard]] HandUse handUse(const api::Hand hand) noexcept
        {
            api::grab::HandInteractionState state{};
            if (s_runtime.grab->getHandInteractionState(s_runtime.client.owner(), hand, &state) != api::Status::Ok) {
                return HandUse::Busy;
            }
            using Flag = api::grab::HandInteractionFlag;
            using Phase = api::grab::HandInteractionPhase;
            constexpr auto bit = [](const Flag flag) { return static_cast<std::uint32_t>(flag); };
            constexpr auto loose = bit(Flag::LooseObject) | bit(Flag::LooseWeapon);
            constexpr auto weaponOrLatch = bit(Flag::FiringGrip) | bit(Flag::PartGrip) | bit(Flag::PartCarry) |
                bit(Flag::NativeWeaponCarry) | bit(Flag::RockGripActive) | bit(Flag::TouchGrab) |
                bit(Flag::FixedSurfaceLatch) | bit(Flag::GlobalSurfaceLatch) | bit(Flag::TransitionSuppressed);
            if ((state.flags & bit(Flag::Valid)) == 0) {
                return HandUse::Busy;
            }
            if (state.phase == Phase::Releasing && (state.flags & weaponOrLatch) == 0) {
                return HandUse::Releasing;
            }
            if ((state.flags & (loose | weaponOrLatch)) == 0 && state.heldBodyCount == 0 &&
                (state.phase == Phase::Idle || state.phase == Phase::Touching || state.phase == Phase::Selecting)) {
                return HandUse::Free;
            }
            const auto loot = s_runtime.hands[handIndex(hand)].lootReference;
            const bool holding = state.phase == Phase::Holding || state.phase == Phase::StashCandidate ||
                state.phase == Phase::ConsumeCandidate;
            return loot != 0 && state.targetFormId == loot && holding && (state.flags & loose) != 0 &&
                    (state.flags & weaponOrLatch) == 0
                ? HandUse::HoldsLoot
                : HandUse::Busy;
        }

        // The stack a looted weapon is equipped from: the one the take names
        // by its ExtraUniqueID, else the first unworn stack, else the first
        // stack (ROCK offers a worn stack's unworn identical copies, which is
        // where a weapon identical to the equipped one lands). Never the worn
        // weapon itself: ROCK's capture refuses a worn stack without a copy.
        [[nodiscard]] std::uint32_t weaponStackIndex(const Take& take) noexcept
        {
            constexpr std::uint32_t kMaxStacks = 64; // ROCK's captureInventoryWeapon limit
            auto* player = RE::PlayerCharacter::GetSingleton();
            auto* object = RE::TESForm::GetFormByID<RE::TESBoundObject>(take.baseFormId);
            if (!player || !player->inventoryList || !object) {
                return 0;
            }
            const RE::BSAutoReadLock lock{ player->inventoryList->rwLock };
            for (const auto& entry : player->inventoryList->data) {
                if (entry.object != object) {
                    continue;
                }
                std::uint32_t unworn = kMaxStacks;
                std::uint32_t index = 0;
                for (auto* stack = entry.stackData.get(); stack && index < kMaxStacks;
                    stack = stack->nextStack.get(), ++index) {
                    if (stack->GetCount() <= 0) {
                        continue;
                    }
                    const auto* tag = stack->extra ? stack->extra->GetByType<RE::ExtraUniqueID>() : nullptr;
                    if (take.uniqueId != 0 && tag && tag->uniqueID == take.uniqueId) {
                        return index;
                    }
                    if (unworn == kMaxStacks && !stack->IsEquipped()) {
                        unworn = index;
                    }
                }
                return unworn == kMaxStacks ? 0 : unworn;
            }
            return 0;
        }

        [[nodiscard]] bool submitEquip(const api::Hand hand, const Take& take) noexcept
        {
            const auto owner = s_runtime.client.owner();
            api::weapon::EquipRequest request{};
            request.hand = hand;
            const auto stackIndex = weaponStackIndex(take);
            auto status = s_runtime.weapon->captureInventoryWeapon(owner, take.baseFormId, stackIndex, &request.item);
            std::uint64_t command = 0;
            if (status == api::Status::Ok) {
                status = s_runtime.weapon->requestInventoryEquip(owner, &request, &command);
            }
            if (status != api::Status::RequestQueued && status != api::Status::Ok) {
                spdlog::warn("ROCK refused to equip {:08X} (stack {}) into the {} hand (status {}); it stays in the "
                             "inventory",
                    take.baseFormId, stackIndex, handName(hand), static_cast<std::uint32_t>(status));
                return false;
            }
            auto& slot = s_runtime.hands[handIndex(hand)];
            slot.delivery = Delivery::Equipping;
            slot.command = command;
            slot.take = take;
            spdlog::info("Equipping {:08X} (stack {}) into the {} hand, command {}", take.baseFormId, stackIndex,
                handName(hand), command);
            return true;
        }

        [[nodiscard]] bool submitGrab(const api::Hand hand, const Take& take, const api::Sample& sample) noexcept
        {
            if (take.weapon) {
                return submitEquip(hand, take);
            }
            api::grab::InventoryItemGrabRequest request{};
            request.hand = hand;
            request.baseFormId = take.baseFormId;
            request.uniqueId = take.uniqueId;
            request.worldGeneration = sample.worldGeneration;
            request.skeletonGeneration = sample.skeletonGeneration;
            request.providerGeneration = sample.providerGeneration;
            std::uint64_t command = 0;
            const auto status = s_runtime.grab->requestInventoryItemGrab(s_runtime.client.owner(), &request, &command);
            if (status != api::Status::RequestQueued && status != api::Status::Ok) {
                spdlog::warn("ROCK refused the take of {:08X} into the {} hand (status {}); it stays in the inventory",
                    take.baseFormId, handName(hand), static_cast<std::uint32_t>(status));
                return false;
            }
            auto& slot = s_runtime.hands[handIndex(hand)];
            slot.delivery = Delivery::Grabbing;
            slot.command = command;
            slot.take = take;
            spdlog::info("Taking {:08X} (uniqueID {}) into the {} hand, command {}", take.baseFormId, take.uniqueId,
                handName(hand), command);
            return true;
        }

        // ROCK's held inventory stash of reference from hand; 0 when refused.
        [[nodiscard]] std::uint64_t requestStash(const api::Hand hand, const std::uint32_t reference,
            const api::Sample& sample) noexcept
        {
            api::grab::HeldInventoryStashRequest request{};
            request.hand = hand;
            request.targetFormId = reference;
            request.worldGeneration = sample.worldGeneration;
            request.skeletonGeneration = sample.skeletonGeneration;
            request.providerGeneration = sample.providerGeneration;
            std::uint64_t command = 0;
            const auto status = s_runtime.grab->requestHeldInventoryStash(s_runtime.client.owner(), &request, &command);
            if (status != api::Status::RequestQueued && status != api::Status::Ok) {
                spdlog::warn("ROCK refused to stash {:08X} from the {} hand (status {})", reference, handName(hand),
                    static_cast<std::uint32_t>(status));
                return 0;
            }
            return command;
        }

        // The hand's loot goes to the inventory first; the take follows once
        // ROCK reports the stash.
        [[nodiscard]] bool submitStash(const api::Hand hand, const Take& take, const api::Sample& sample) noexcept
        {
            auto& slot = s_runtime.hands[handIndex(hand)];
            const auto command = requestStash(hand, slot.lootReference, sample);
            if (!command) {
                return false;
            }
            spdlog::info("Swapping in the {} hand: stashing {:08X} for {:08X}, command {}", handName(hand),
                slot.lootReference, take.baseFormId, command);
            slot.delivery = Delivery::Stashing;
            slot.command = command;
            slot.take = take;
            return true;
        }

        [[nodiscard]] std::uint32_t wornCopies(const RE::BGSInventoryItem::Stack& stack) noexcept
        {
            using Flag = RE::BGSInventoryItem::Stack::Flag;
            return static_cast<std::uint32_t>(stack.flags.any(Flag::kSlotIndex1)) + stack.flags.any(Flag::kSlotIndex2) +
                stack.flags.any(Flag::kSlotIndex3);
        }

        // Wears the apparel ROCK just stashed: the stack with its exact
        // instance data and nothing worn. A copy identical to one already
        // worn merges into the worn stack, and stays in the inventory.
        void wearStashedItem(const api::Hand hand, HandSlot& slot) noexcept
        {
            auto* player = RE::PlayerCharacter::GetSingleton();
            auto* equipManager = RE::ActorEquipManager::GetSingleton();
            auto* armor = slot.wear.armor;
            if (!player || !player->inventoryList || !equipManager || !armor) {
                spdlog::warn("Cannot wear {:08X}: player, inventory or equip manager unavailable",
                    armor ? armor->GetFormID() : 0);
                return;
            }
            std::optional<std::uint32_t> stackId{};
            {
                const RE::BSAutoReadLock lock{ player->inventoryList->rwLock };
                for (const auto& entry : player->inventoryList->data) {
                    if (entry.object != armor) {
                        continue;
                    }
                    std::uint32_t index = 0;
                    for (auto* stack = entry.stackData.get(); stack; stack = stack->nextStack.get(), ++index) {
                        const auto* extra = stack->extra ? stack->extra->GetByType<RE::ExtraInstanceData>() : nullptr;
                        const auto* instance = extra ? extra->data.get() : nullptr;
                        if (stack->GetCount() > 0 && wornCopies(*stack) == 0 && instance == slot.wear.instance.get()) {
                            stackId = index;
                            break;
                        }
                    }
                    break;
                }
            }
            if (!stackId) {
                spdlog::info("{:08X} from the {} hand stays in the inventory: an identical one is already worn, or a "
                             "stash converter took it",
                    armor->GetFormID(), handName(hand));
                return;
            }
            const RE::BGSObjectInstance object(armor, slot.wear.instance.get());
            const bool accepted =
                equipManager->EquipObject(player, object, *stackId, 1, nullptr, true, false, true, true, false);
            spdlog::info("Wearing {:08X} from the {} hand (stack {}): {}", armor->GetFormID(), handName(hand), *stackId,
                accepted ? "accepted" : "refused by the game");
        }

        // Starts the wear: ROCK puts the pressed apparel into the inventory,
        // then wearStashedItem equips it. ROCK stashes only what one hand
        // holds, so a second hand on the same apparel lets go first; ROCK runs
        // the two commands in order in the same update.
        void submitWear(const api::Hand hand, HandSlot& slot, RE::TESObjectREFR& reference,
            const api::Sample& sample) noexcept
        {
            const auto referenceFormId = reference.GetFormID();
            slot.press = {};
            auto* armor = reference.GetObjectReference() ? reference.GetObjectReference()->As<RE::TESObjectARMO>()
                                                         : nullptr;
            const auto* extra =
                reference.extraList ? reference.extraList->GetByType<RE::ExtraInstanceData>() : nullptr;
            const auto owner = s_runtime.client.owner();
            const auto peer = otherHand(hand);
            api::grab::HandInteractionState peerState{};
            if (s_runtime.grab->getHandInteractionState(owner, peer, &peerState) == api::Status::Ok &&
                peerState.targetFormId == referenceFormId &&
                (peerState.flags & static_cast<std::uint32_t>(api::grab::HandInteractionFlag::LooseObject)) != 0) {
                api::grab::ForceReleaseRequest release{};
                release.hand = peer;
                release.flags = static_cast<std::uint32_t>(api::grab::ForceReleaseFlag::RequireMatchingTarget) |
                    static_cast<std::uint32_t>(api::grab::ForceReleaseFlag::ImmediateCollisionRestore);
                release.targetFormId = referenceFormId;
                release.worldGeneration = sample.worldGeneration;
                release.skeletonGeneration = sample.skeletonGeneration;
                release.providerGeneration = sample.providerGeneration;
                std::uint64_t releaseCommand = 0;
                const auto status = s_runtime.grab->requestForceRelease(owner, &release, &releaseCommand);
                if (status != api::Status::RequestQueued && status != api::Status::Ok) {
                    spdlog::warn("ROCK refused to release {:08X} from the {} hand for the wear (status {})",
                        referenceFormId, handName(peer), static_cast<std::uint32_t>(status));
                    return;
                }
            }
            const auto command = requestStash(hand, referenceFormId, sample);
            if (!armor || !command) {
                return;
            }
            slot.wear = { armor, extra ? extra->data : RE::BSTSmartPointer<RE::TBO_InstanceData>{} };
            slot.delivery = Delivery::WearStashing;
            slot.command = command;
            spdlog::info("Pressed {:08X} (reference {:08X}) to the body for {:.1f} s with the {} hand; stashing to wear, "
                         "command {}",
                armor->GetFormID(), referenceFormId, kWearPressSeconds, handName(hand), command);
        }

        // Counts how long each hand presses held apparel against the body.
        void updateWearPresses(const api::core::Snapshot& snapshot) noexcept
        {
            using Flag = api::grab::HandInteractionFlag;
            using Phase = api::grab::HandInteractionPhase;
            constexpr auto bit = [](const Flag flag) { return static_cast<std::uint32_t>(flag); };
            constexpr auto weaponOrLatch = bit(Flag::FiringGrip) | bit(Flag::PartGrip) | bit(Flag::PartCarry) |
                bit(Flag::NativeWeaponCarry) | bit(Flag::RockGripActive) | bit(Flag::TouchGrab) |
                bit(Flag::FixedSurfaceLatch) | bit(Flag::GlobalSurfaceLatch) | bit(Flag::TransitionSuppressed);
            const auto owner = s_runtime.client.owner();
            // A wear started this frame; the other hand on the same apparel
            // never starts a second one.
            std::uint32_t wearing = 0;
            for (const auto hand : { api::Hand::Right, api::Hand::Left }) {
                auto& slot = s_runtime.hands[handIndex(hand)];
                auto& press = slot.press;
                if (slot.delivery != Delivery::Idle || (wearing != 0 && press.reference == wearing)) {
                    press = {};
                    continue;
                }
                api::grab::HandInteractionState state{};
                const bool holdingLoose =
                    s_runtime.grab->getHandInteractionState(owner, hand, &state) == api::Status::Ok &&
                    (state.flags & bit(Flag::Valid)) != 0 && (state.flags & bit(Flag::LooseObject)) != 0 &&
                    (state.flags & weaponOrLatch) == 0 && state.targetFormId != 0 &&
                    (state.phase == Phase::Holding || state.phase == Phase::StashCandidate ||
                        state.phase == Phase::ConsumeCandidate);
                if (!holdingLoose) {
                    press = {};
                    continue;
                }
                if (press.reference != state.targetFormId || press.gripSequence != state.gripSequence) {
                    auto* reference = RE::TESForm::GetFormByID<RE::TESObjectREFR>(state.targetFormId);
                    auto* base = reference ? reference->GetObjectReference() : nullptr;
                    press = {};
                    press.reference = state.targetFormId;
                    press.gripSequence = state.gripSequence;
                    press.apparel =
                        base && base->Is(RE::ENUM_FORM_ID::kARMO) && base->GetPlayable(base->GetBaseInstanceData());
                }
                if (!press.apparel) {
                    continue;
                }
                api::grab::HeldBodyTouch touch{};
                const bool pressed = s_runtime.grab->getHeldBodyTouch(owner, hand, &touch) == api::Status::Ok &&
                    touch.referenceFormId == press.reference && (touch.zoneMask & kWearZoneMask) != 0;
                const auto frame = snapshot.sample.frameIndex;
                if (!pressed || !std::isfinite(snapshot.deltaSeconds) || snapshot.deltaSeconds <= 0.0f) {
                    press.seconds = 0.0f;
                    press.lastFrame = 0;
                    continue;
                }
                press.seconds = press.lastFrame != 0 && frame == press.lastFrame + 1
                    ? press.seconds + snapshot.deltaSeconds
                    : 0.0f;
                press.lastFrame = frame;
                if (press.seconds < kWearPressSeconds) {
                    continue;
                }
                if (auto* reference = RE::TESForm::GetFormByID<RE::TESObjectREFR>(press.reference)) {
                    wearing = press.reference;
                    submitWear(hand, slot, *reference, snapshot.sample);
                } else {
                    press = {};
                }
            }
        }

        // An equipped weapon is a weapon, not loot: the hand keeps it until
        // the player holsters or drops it.
        void pollEquip(const api::Hand hand, HandSlot& slot) noexcept
        {
            api::weapon::EquipResult result{};
            const auto status =
                s_runtime.weapon->getInventoryEquipResult(s_runtime.client.owner(), slot.command, &result);
            using State = api::weapon::EquipState;
            if (status == api::Status::Ok && (result.state == State::Queued || result.state == State::Switching)) {
                return;
            }
            if (status != api::Status::Ok) {
                spdlog::warn("Equip of {:08X} into the {} hand: command {} no longer known to ROCK (status {})",
                    slot.take.baseFormId, handName(hand), slot.command, static_cast<std::uint32_t>(status));
            } else if (result.state == State::Succeeded) {
                spdlog::info("Equipped {:08X} into the {} hand (slot {})", slot.take.baseFormId, handName(hand),
                    result.weaponSlot);
            } else {
                spdlog::info("Equip of {:08X} into the {} hand ended state={} failure={}; it stays in the inventory",
                    slot.take.baseFormId, handName(hand), static_cast<std::uint32_t>(result.state),
                    static_cast<std::uint32_t>(result.failure));
            }
            slot.command = 0;
            slot.delivery = Delivery::Idle;
        }

        void pollDeliveries() noexcept
        {
            for (const auto hand : { api::Hand::Right, api::Hand::Left }) {
                auto& slot = s_runtime.hands[handIndex(hand)];
                if (slot.delivery == Delivery::Equipping) {
                    pollEquip(hand, slot);
                    continue;
                }
                if (slot.delivery != Delivery::Stashing && slot.delivery != Delivery::Grabbing &&
                    slot.delivery != Delivery::WearStashing) {
                    continue;
                }
                api::grab::InteractionCommandResult result{};
                const auto status =
                    s_runtime.grab->getInteractionCommandResult(s_runtime.client.owner(), slot.command, &result);
                if (status == api::Status::Ok && result.state == api::grab::InteractionCommandState::Queued) {
                    continue;
                }
                const bool succeeded =
                    status == api::Status::Ok && result.state == api::grab::InteractionCommandState::Succeeded;
                const char* const step = slot.delivery == Delivery::Grabbing ? "Take" : "Stash";
                if (status != api::Status::Ok) {
                    spdlog::warn("{} for {:08X} in the {} hand: command {} no longer known to ROCK (status {})", step,
                        slot.take.baseFormId, handName(hand), slot.command, static_cast<std::uint32_t>(status));
                } else if (!succeeded) {
                    spdlog::info("{} for {:08X} in the {} hand ended state={} failure={}", step, slot.take.baseFormId,
                        handName(hand), static_cast<std::uint32_t>(result.state),
                        static_cast<std::uint32_t>(result.failure));
                }
                slot.command = 0;
                if (slot.delivery == Delivery::WearStashing) {
                    if (slot.lootReference == result.targetFormId) {
                        slot.lootReference = 0;
                    }
                    if (succeeded) {
                        wearStashedItem(hand, slot);
                    }
                    slot.wear = {};
                    slot.delivery = Delivery::Idle;
                    continue;
                }
                if (slot.delivery == Delivery::Stashing) {
                    // Stashed or not, the old item is no longer this hand's
                    // loot. The take goes in only if the hand is now free.
                    slot.lootReference = 0;
                    slot.delivery = Delivery::AwaitingGrab;
                    continue;
                }
                if (succeeded) {
                    slot.lootReference = result.targetFormId;
                    spdlog::info("Took {:08X} into the {} hand (reference {:08X})", slot.take.baseFormId,
                        handName(hand), result.targetFormId);
                } else {
                    spdlog::info("{:08X} stays in the inventory", slot.take.baseFormId);
                }
                slot.delivery = Delivery::Idle;
            }
        }

        void submitAwaitingGrabs(const api::core::Snapshot& snapshot) noexcept
        {
            for (const auto hand : { api::Hand::Right, api::Hand::Left }) {
                auto& slot = s_runtime.hands[handIndex(hand)];
                if (slot.delivery != Delivery::AwaitingGrab) {
                    continue;
                }
                const auto use = handUse(hand);
                if (use == HandUse::Releasing) {
                    continue;
                }
                slot.delivery = Delivery::Idle;
                if (use != HandUse::Free) {
                    spdlog::info("The {} hand did not come free; {:08X} stays in the inventory", handName(hand),
                        slot.take.baseFormId);
                    continue;
                }
                static_cast<void>(submitGrab(hand, slot.take, snapshot.sample));
            }
        }

        // Each take goes to the pointing hand, else the other hand: a free
        // hand takes it at once, a hand holding the addon's earlier take
        // swaps that item into the inventory first. A hand mid-delivery is
        // skipped.
        void submitQueuedTakes(const api::core::Snapshot& snapshot) noexcept
        {
            for (std::size_t i = 0; i < s_runtime.queued; ++i) {
                const auto& take = s_runtime.queue[i];
                bool delivered = false;
                for (const auto hand : { take.pointingHand, otherHand(take.pointingHand) }) {
                    if (s_runtime.hands[handIndex(hand)].delivery != Delivery::Idle) {
                        continue;
                    }
                    const auto use = handUse(hand);
                    if (use == HandUse::Free) {
                        delivered = submitGrab(hand, take, snapshot.sample);
                    } else if (use == HandUse::HoldsLoot) {
                        delivered = submitStash(hand, take, snapshot.sample);
                    }
                    if (delivered) {
                        break;
                    }
                }
                if (!delivered) {
                    spdlog::info("No free hand for {:08X}; it stays in the inventory", take.baseFormId);
                }
            }
            s_runtime.queued = 0;
        }

        void ROCK_CALL onRockFrame(const api::core::Snapshot* snapshot, void*)
        {
            try {
                if (!snapshot || !bound()) {
                    return;
                }
                pollDeliveries();
                // A menu or a world transition keeps queued takes and awaiting
                // grabs for the next gameplay frame; ROCK's generation guards
                // refuse stale requests.
                if (!snapshot->providerReady || !snapshot->frikSkeletonReady || snapshot->menuBlocking ||
                    snapshot->configBlocking) {
                    for (auto& slot : s_runtime.hands) {
                        slot.press = {};
                    }
                    return;
                }
                submitAwaitingGrabs(*snapshot);
                if (s_runtime.queued) {
                    submitQueuedTakes(*snapshot);
                }
                updateWearPresses(*snapshot);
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
            const auto* weapon = RE::TESForm::GetFormByID<RE::TESObjectWEAP>(event.baseObjectFormID);
            const auto type = weapon ? weapon->weaponData.type.get() : RE::WEAPON_TYPE::kGrenade;
            s_runtime.queue[s_runtime.queued++] = { event.baseObjectFormID, event.uniqueID,
                right ? api::Hand::Right : api::Hand::Left,
                weapon && type != RE::WEAPON_TYPE::kGrenade && type != RE::WEAPON_TYPE::kMine };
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
            spdlog::error("Loot to Hand stays off: {} (status {}). It needs ROCK with Grab 2.2, Input 2.1 and Weapon 2.0.", what,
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
                status = s_runtime.client.acquire(
                    bits(api::weapon::Permission::Read, api::weapon::Permission::Write), s_runtime.weapon);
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
                s_runtime.weapon = nullptr;
                reportBindFailure("ROCK refused the binding", status);
                return;
            }
            spdlog::info("Bound ROCK Core 2.0, Grab 2.2, Input 2.1 and Weapon 2.0");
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
        s_runtime.hands = {};
    }
}
