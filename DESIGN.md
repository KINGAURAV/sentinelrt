# Design

Mission Control (`target/web/index.html`) uses the **Floor Tape** world: the console reads like the warehouse floor the robot drives on. See PRODUCT.md for audience and purpose.

## Principle
One element owns the screen: the verdict strip, **AI policy asks** (blue) against **Motors get** (safety yellow), with the rule that fired. Everything else supports it.

## Colour
| Token | Hex | Job |
|---|---|---|
| concrete | #D8D5CD | page ground |
| slab | #CAC6BC | aisle floor plan |
| paper | #F5F3EE | panel surface |
| ink | #17150F | text, borders, header, the robot |
| tape | #FFC72C | lane lines, what reaches the motors, active toggles' text |
| blue | #1F4E9C | anything the AI proposes; mission workloads; current model version |
| rack | #E2571E | safety workloads; the rule that fired; gate events |
| ok / warn / bad | #2E7D4F / #F0A202 / #C62828 | NOMINAL / DEGRADED / SAFE and health only |

No other hues. Hazard stripes (tape/ink) appear in exactly two places: the header's lower edge and the gate cell **only while the gate overrides the AI**.

## Type
Self-contained (the robot may be offline): Barlow Condensed 700 and Barlow 400/600 are embedded as base64 WOFF2. Condensed uppercase for labels, numerals and headings; Barlow for sentences. Numbers use tabular figures. The server caps responses at 128 KB (`BODY_MAX` in `sentinel_http.c`), and the page is about 102 KB, so don't add weights without raising that cap.

## Shape and depth
Square corners and 2px ink borders. Elevation is the border, with no shadows. Destructive controls (Crash AI, CPU hog all cores) sit in their own red-ruled group.

## State
- Mode severity ramps in size: NOMINAL is a small green block, DEGRADED a larger amber block, and in SAFE the whole header turns red. These are hard snaps with no fades.
- Active fault toggles: ink fill, tape label, "ON ·" prefix.
- Workload tags: ON TIME, BUSY, SHADOW, AT RISK (forecast), DOWN / STALLED / MISSING.
- No data for more than 1.5 s (for example during the all-cores hog): verdict numbers dim and a red line says how long it has been.
- New events land with a 1.2 s tape-yellow fade, the one authored motion. It is disabled under reduced motion.

## Layout
- 1500 px and wider: verdict / floor · faults · rollout / workloads · events.
- Narrower: two columns.
- Under 900 px: one column, with the verdict stacked.
