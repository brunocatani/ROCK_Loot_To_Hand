#pragma once

/*
 * Loot to Hand: an item taken one at a time through the quick-loot view (a
 * wand pointing at a container, no container or barter menu open) lands in
 * the hand whose wand points at that container, or in the other hand when
 * that one is busy. A hand still holding the item the addon put there swaps
 * it: that item goes to the inventory and the new one takes its place. With
 * no such hand the take stays in the inventory. The full container menu and
 * script transfers keep the game's behaviour.
 *
 * ROCK does the physical part through Grab requestInventoryItemGrab (drop the
 * exact stack at the hand, grab it, return it to the inventory on failure)
 * and requestHeldInventoryStash (the shoulder stash's transfer of the held
 * item); this addon owns admission, hand choice and which held reference it
 * placed. A weapon take is equipped into the chosen hand through Weapon
 * requestInventoryEquip instead of held. Weapon grips, carries and other
 * held objects are never swapped.
 *
 * Held apparel pressed against the body (Grab getHeldBodyTouch) for two
 * seconds is stashed through requestHeldInventoryStash and then worn.
 *
 * Thread model: every function here and every callback it installs runs on
 * the game's main thread (F4SE messages, the container-changed sink, ROCK's
 * frame callback). A container event raised on another thread (Papyrus item
 * transfers) is refused by ROCK's game-thread Input call and never queued, so
 * the queue has a single thread and no lock.
 */
namespace rock_loot_to_hand
{
    // Registers the container-changed sink and binds ROCK. Repeats only what
    // has not succeeded yet, so each session start can call it.
    void start() noexcept;

    // Forgets queued takes, deliveries and placed references (a game load or
    // a new game). Grabs ROCK already started finish or return their item to
    // the inventory on ROCK's side.
    void reset() noexcept;
}
