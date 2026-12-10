# Extranet Co-op

A 2-4 player co-op mod for the **Mass Effect Legendary Edition** trilogy: three ASI plugins,
`ExtranetCoop_ME1.asi`, `ExtranetCoop_ME2.asi` and `ExtranetCoop_ME3.asi`, built from this one code base.

The host's game is the truth: enemies, doors, conversations, saves and credits run on the host. Each co-op player
controls one of the host's squadmates, and votes in the host's conversations.

* **Play it:** download the released mod from its Nexus Mods page. You need an ASI loader for the Legendary Edition
  and the game build 2.0.0.48602.
* **Build it:** see [BUILDING.txt](BUILDING.txt). This repo holds the current development source; the versions in
  `src/Network/PacketDefs.hpp` may be ahead of the last release, and players can only join a host running the exact
  same version.
* **Third-party code:** [THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt). MinHook, ENet and Dear ImGui are git
  submodules (`git clone --recurse-submodules`).

Mass Effect is a trademark of EA International (Studio and Publishing) Ltd. This mod is not made, endorsed or
supported by BioWare or Electronic Arts. It contains no game files.
