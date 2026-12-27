# mod-aoe-loot

Fork of [mod-aoe-loot](https://github.com/azerothcore/mod-aoe-loot) by the AzerothCore team, which loots every nearby corpse with one click instead of one corpse at a time. This fork makes it fair in groups and adds a few switches.

<!-- screenshot: One loot window holding the drops of a whole pack of defeated enemies (docs/mod-aoe-loot.png) -->

- Shared quest drops give each group member their own copy; free-for-all and condition-restricted drops go straight to the right player's bags.
- Each character's `.aoeloot on` or `.aoeloot off` choice is saved when `EnablePlayerSettings = 1` in worldserver.conf.
- `AOELoot.Bots` lets playerbots loot this way too (off by default).
- `AOELoot.CleanCorpses` stops a corpse sparkling once it holds nothing that player can take.

## Install

Clone into your AzerothCore source: `git clone https://github.com/Tofu-Worldview-AzerothCore/mod-tofu-aoe-loot modules/mod-aoe-loot`, re-run CMake, and rebuild. Copy `conf/mod_aoe_loot.conf.dist` to `mod_aoe_loot.conf`.

License: AGPL-3.0. Maintained for [Tofu Worldview](https://github.com/Tofu-Worldview-AzerothCore).
