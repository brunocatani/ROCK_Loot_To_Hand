#pragma once

/*
 * Loot to Hand: an item taken one at a time through the quick-loot view (a
 * wand pointing at a container, no container or barter menu open) lands in
 * the hand whose wand points at that container, or in the other hand when
 * that one is busy. With no free hand it stays in the inventory. The full
 * container menu and script transfers keep the game's behaviour.
 *
 * ROCK does the physical part through Grab requestInventoryItemGrab (drop the
 * exact stack at the hand, grab it, return it to the inventory on failure);
 * this addon owns admission and hand choice.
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

    // Forgets queued takes (a game load or a new game). Grabs ROCK already
    // started finish or return their item to the inventory on ROCK's side.
    void reset() noexcept;
}
