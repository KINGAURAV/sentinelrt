# Product

<!-- impeccable:product-schema 1 -->

## Platform

web

## Users
Primary: hackathon judges (QNX Global Hackathon 2026) watching a demo video of under three minutes, usually on YouTube, often at small size and with compression. They decide in seconds whether the project is real and impressive.
Secondary: robotics engineers who run SentinelRT on a QNX robot and use Mission Control hands-on to inject faults, watch timing, and roll out models. The screen must hold up as a working tool for them, not only as a video prop.

## Product Purpose
SentinelRT is a runtime supervisor for AI robots on QNX 8.0. It keeps safety tasks on deadline while AI workloads misbehave, and explains every incident from the QNX kernel trace (Deadline Doctor). Mission Control is the live console served by the robot itself: it shows the robot, the safety gate, real-time workload timing, rollouts and events, and lets the operator trigger every fault and rollout from a button.
Success for this screen: within a few seconds a viewer understands "AI proposes, real time decides": the AI's proposed command and what the safety gate actually lets through to the motors, side by side, live.

## Positioning
The AI never drives the motors directly. A real-time safety gate on a reserved core owns the motors and caps or overrides whatever the AI proposes; the supervisor forecasts deadline breaches before they happen and fails safe in tens of milliseconds. Every claim on the screen comes from the running QNX system, not a simulation of the UI.

## Operating Context
- Served by `sentinel-http` on the robot (port 8081); the browser polls `/status`, `/world` (every 100 ms) and `/events`, and buttons POST `/fault?name=` and `/swap?workload=perception&version=`.
- Recorded for the demo video at 1920x1080 on a Mac browser, through a tunnel from a QEMU x86_64 QNX 8.0 VM.
- During "CPU hog, all cores" the robot's own web server is starved for about 8 s, so the page freezes and then catches up. That is part of the demo.
- Scripted sequence (docs/VIDEO.md): policy hallucinates, person steps in, thermal ramp, crash AI, CPU hog isolated / all cores, rollout v3 (rejected in shadow) then v2 (committed).

## Capabilities and Constraints
- Single self-contained HTML file (`target/web/index.html`), no build step, no external requests: the robot may be offline. Fonts must be system fonts or embedded.
- Modes: NOMINAL, DEGRADED, SAFE. Workloads: safety_gate and control_loop (safety, core 0, 10 ms deadline), perception (mission, 33.3 ms deadline, versions v1-v5).
- Safety gate rules: speed limit (vmax), braking/stopping distance, person zone (slow 2 m, stop 1 m), dead-man.
- Faults: hallucinate, person, overload, ramp (toggles); crash, freeze, hog, hog_all (one-shot).
- Rollout: shadow run against a p99 budget, wait for a safe point (robot idle), promote, commit after 300 healthy cycles, or reject/roll back.
- Terminology to keep: Mission Control, safety gate, shadow, safe point, NOMINAL / DEGRADED / SAFE, Deadline Doctor.

## Brand Commitments
- Tagline: "AI proposes, real time decides."
- Built by the team behind EdgeOS (edge-os.tech); EdgeOS may be mentioned only with facts public on its website.

## Evidence on Hand
- Live data from the running robot; measured results in `logs/` (control loop 0 misses, SAFE in 30 ms, restart in 200 ms, cpu_hog 99.2% of core 0).
- Deadline Doctor HTML reports in `logs/*_report.html`.
- No customers, deployments or benchmarks beyond `logs/`; none may be invented.

## Product Principles
- Show the override: the gap between what the AI asks for and what the motors get is the story.
- Every number is live and real; nothing decorative pretends to be data.
- State changes must be unmistakable at video size: a viewer should never need to read small text to know what just happened.
- It is a working console, not a poster: every control stays usable and honest.

## Accessibility & Inclusion
State is never conveyed by colour alone (mode names and labels always present); text stays legible at 1080p video compression.
