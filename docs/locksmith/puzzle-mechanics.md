# Gothic 1 Remake lockpicking mechanics

## Evidence and open questions

Alkimia confirmed that patch 1.0.1 (CL168781) added a difficulty indicator shown before attempting a lock. Record the build number with each experiment so later UI changes can be distinguished from detector failures. [Alkimia's patch notes](https://store.steampowered.com/news/posts/?enddate=1781265730&feed=steam_community_announcements)

The community references provide leads for experiments across locks, training tiers, and builds. [Community lock database](https://gothic1remake.th.gl/de/lockpicking) · [Steam community guide](https://steamcommunity.com/sharedfiles/filedetails/?id=3769188936)

| Question | Reported behavior | Broader experiment |
|---|---|---|
| Plate counts by difficulty | The database lists locks with four to seven rows. A verified mapping from the displayed difficulty to row count is unavailable. | Capture the difficulty prompt and initial interface for each available rating. Include two locks per rating where possible. |
| Positions, selection, and actions | The guide reports seven positions per plate, a highlighted selection, and horizontal steps. | Capture selection-only changes, then both travel limits and an interior step. Confirm which displayed rows can be selected. |
| Connections and direction | Both sources describe same- and opposite-direction effects. The guide reports directed, non-transitive effects. | Record all row positions before and after individual moves. Probe each row directly, including both directions and a case where a moved row has its own outgoing effect. |
| Boundary and partial moves | Both sources report that a move is rejected when any affected plate would cross a boundary. | Compare selected-at-boundary and linked-at-boundary cases after the interface settles. Record any durability feedback or other state changes. |
| Goal | Both sources describe centering every pin. | Record the final settled state before the winning move and the resulting completion sequence. Check for any separate confirmation step. |
| Training and failures | The references disagree about which training tiers remove links. The guide reports that trained players retain positions on breakage. | Compare the same lock across training tiers, recording successful moves, blocked moves, breakage, and the next attempt. |
| Initial state | The database publishes chest-specific solutions. Repeatability at a fixed proficiency and build remains unverified. | Compare initial positions and single-action responses after cancel/reopen, reset, and reloading the same checkpoint manually. |
| Animation and visibility | The difficulty indicator is confirmed. Selection appearance, link visibility, and the duration of partial transitions remain to be characterized. | Record continuously through opening, selection, individual moves, completion, and cancellation. Compare separate stable stills against intermediate frames. |

## Observations from the six-plate door recording

The fixture is the door in the small cave behind Cavalorn’s hut, as identified by the player. The settings and character screenshots show game build **CL 176207**, character level **7** (*Novize*), and lockpicking rank **II** (*Schlösserknacken*). The 1920×1080, 60 fps, BT.709 recording shows the German keyboard UI and three lit difficulty icons out of four at 9 seconds. The UI scale is unknown. Plates are numbered from top to bottom throughout this project.

- The same six pins stay in fixed screen locations as their plates slide diagonally. Each moving plate has a row of seven holes. The position is the index of the occupied hole within that row relative to the center. A positive change means the pin occupies a hole farther along the row toward screen-right while the plate itself moves toward screen-left.
- At 9 seconds the bottom plate is highlighted in a cool blue-violet color. At 12.75 seconds the third plate is highlighted and the positions are unchanged. The opening positions are `1 1 3 1 0 -2`.
- A centered pin visibly rises and shows a red cap. The separate unlock clip confirms the all-centered goal for this door.
- Near 62.5 seconds both the first and sixth pins are at the negative boundary. The pick count falls from 22 to 21 by 65 seconds and the positions persist. The count falls again, from 21 to 20, near 94.5 seconds while the positions persist. These observations establish persistence for both breakages in this session. The exact triggering inputs, linked-only boundary behavior, and effects of different training tiers remain unverified.
- The calibrated hole positions are enough to read the pin indices in settled frames. The recording supplies no verified static indicator for link direction or adjacency. The action table below comes from before/after movement rather than a single screenshot.

### Measured action effects

The signed offsets are changes in pin index, in top-to-bottom order. Both directions are present for all six plates. The reverse pairs in this recording negate one another.

| Plate | Offsets for increased pin index | Increasing move, seconds | Decreasing move, seconds |
|---|---|---|---|
| 1 | `+1 0 0 0 0 +1` | 36.25 → 36.75 | 56.50 → 57.25 |
| 2 | `+1 +1 0 0 0 0` | 81.25 → 81.75 | 38.25 → 38.75 |
| 3 | `+1 0 +1 -1 -1 0` | 41.25 → 42.00 | 17.25 → 18.00 |
| 4 | `0 -1 0 +1 0 +1` | 87.00 → 88.00 | 20.25 → 21.50 |
| 5 | `0 0 0 0 +1 0` | 34.25 → 34.75 | 24.25 → 24.75 |
| 6 | `0 0 0 +1 -1 +1` | 29.25 → 30.25 | 91.00 → 91.75 |

Moving plate 2 moves plate 1 while leaving plate 6 in place. Moving plate 1 directly moves plate 6. This is evidence of a directed, non-transitive effect for this door. The [recorded puzzle input](../../tests/Locksmith/fixtures/recorded-six-plate-door.txt) supplies exactly these offsets. It models a boundary crossing as an atomic rejection, which is consistent with the references but still needs a controlled linked-only boundary test.

## Successful unlock

The player followed the 21-move sequence on build CL 176207 at lockpicking rank II and supplied screenshots at intermediate checkpoints. In the final clip at 6.50 seconds, plate 6 is highlighted and the pin positions are `0 0 0 1 -1 1`. The final D tap on plate 6 applies `0 0 0 -1 +1 -1`. At 7.60 seconds, all six pins are centered with raised red caps, and the plate highlight is gone. The minigame closes by 9.50 seconds, and the door is open at 14.50 seconds. The clip shows one successful attempt for this fixture.

## Independent difficulty-3 chest

The player supplied a 1920×1080 chest screenshot and left the chest minigame running on the Windows VM. The door calibration recognized the chest despite the different title and background. It read the six opening positions, `-2 -3 -3 -3 -2 1` from back to front, and identified the highlighted front plate as plate 6.

Both directions were measured for each plate using VM screenshots between individual probes. The successful D probe on plate 6 moved only its own pin from `1` to `0`. With the state at `-2 -3 -3 -3 -2 0`, pressing A on plate 5 left every pin in place. Its measured offsets are `-1 -1 0 0 +1 -1`. Plate 5 had room to move, but plate 2 was already at `-3`. This confirms atomic rejection at a linked plate's boundary for this chest.

The [chest fixture](../../tests/Locksmith/fixtures/recorded-six-plate-chest.txt) records the measured action table. The solver found a 20-move sequence from the opening state. The VM test matched all eight intermediate checkpoints, including `0 0 0 0 0 1` before the last move. The final D tap raised all six red pins, the chest inventory opened, and the lab reported no matching lock geometry in the inventory view.

## Difficulty-4 chest

The [difficulty-4 fixture](../../tests/Locksmith/fixtures/recorded-difficulty-four-chest.txt) records the opening positions `0 2 3 3 -3 1` and both measured directions for each plate. The solver replayed a 19-move solution from that state. In the successful VM attempt, the player followed the overlay from A on plate 1 to the final D on plate 6. The chest inventory appeared and the overlay cleared.
