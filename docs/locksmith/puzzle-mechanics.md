# Gothic 1 Remake lockpicking mechanics

## Evidence and open questions

Alkimia confirmed that patch 1.0.1 (CL168781) added a difficulty indicator shown before attempting a lock. Record the build number with each experiment so later UI changes can be distinguished from detector failures. [Alkimia's patch notes](https://store.steampowered.com/news/posts/?enddate=1781265730&feed=steam_community_announcements)

The community references are leads for experiments. They provide neither a controlled recording for the target build nor a visual encoding for all the links. No movement rule has been experimentally confirmed for Locksmith yet. [Community lock database](https://gothic1remake.th.gl/de/lockpicking) · [Steam community guide](https://steamcommunity.com/sharedfiles/filedetails/?id=3769188936)

| Question | Reported behavior | Experiment |
|---|---|---|
| Plate counts by difficulty | The database lists locks with four to seven rows. A verified mapping from the displayed difficulty to row count is unavailable. | Capture the difficulty prompt and initial interface for each available rating. Include two locks per rating where possible. |
| Positions, selection, and actions | The guide reports seven positions per plate, a highlighted selection, and horizontal steps. | Capture selection-only changes, then both travel limits and an interior step. Confirm which displayed rows can be selected. |
| Connections and direction | Both sources describe same- and opposite-direction effects. The guide reports directed, non-transitive effects. | Record all row positions before and after individual moves. Probe each row directly, including both directions and a case where a moved row has its own outgoing effect. |
| Boundary and partial moves | Both sources report that a move is rejected when any affected plate would cross a boundary. | Compare selected-at-boundary and linked-at-boundary cases after the interface settles. Record any durability feedback or other state changes. |
| Goal | Both sources describe centering every pin. | Record the final settled state before the winning move and the resulting completion sequence. Check for any separate confirmation step. |
| Training and failures | The references disagree about which training tiers remove links. The guide reports that trained players retain positions on breakage. | Compare the same lock across training tiers, recording successful moves, blocked moves, breakage, and the next attempt. |
| Initial state | The database publishes chest-specific solutions. Repeatability at a fixed proficiency and build remains unverified. | Compare initial positions and single-action responses after cancel/reopen, reset, and reloading the same checkpoint manually. |
| Animation and visibility | The difficulty indicator is confirmed. Selection appearance, link visibility, and the duration of partial transitions remain to be characterized. | Record continuously through opening, selection, individual moves, completion, and cancellation. Compare separate stable stills against intermediate frames. |

The first target is one reproducible difficulty-3 or difficulty-4 lock on an unmodified game build. If the game does not expose all movement effects in a single frame, a screenshot alone cannot identify the full state. Test whether ordinary manual moves reveal enough effects without trying a potentially blocked move on the player's behalf. Guidance requires sufficient evidence for every action admitted by the solver.
