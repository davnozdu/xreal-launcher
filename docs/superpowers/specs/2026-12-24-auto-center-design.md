# Auto Center (approved by the user 2026-12-24)
Why: the anchored screen ends up off to the side and has to be recentered by hand; what moves it must not be noticed, no jerks.
- Drift layer: running mean of the head's heading against the screen; beyond 2.5 deg the screen is turned about the vertical towards it, mostly while the head itself turns (6 % of the head's speed), at rest 0.05 deg/s.
- Middle layer: 15-40 deg aside, head quiet for 8 s -> glide. Far layer: >40 deg (or 25 deg up/down) for 2.5 s, as before.
- Every automatic glide starts and stops at zero speed (minimum jerk); the head-position reference moves with it.
- Vertical has no drift layer: gravity fixes it. Off with the keyboard; no drift layer on wide screens or lying down.
- Setting auto_center = 0 OFF / 1 SOFT (default) / 2 FAST. Lying Mode has its own switch and still moves the screen when OFF.
Rejected: only lowering the 40 deg limit (moves on glances), FOLLOW (always moves).
Plan: dp/dp_center.h + test on synthetic data and on the recording -> dpgdc.c -> menu row -> install with backups.
Changed after the first look (user: faster, as soft as possible): far wait 2.5 -> 1.8 s, middle wait 8 -> 5 s, 45 deg in 1.5 instead of 2.1 s, braking longer than starting.
Second change (user: far turns react too slowly, but looks into the corners of a game must not move the screen): the wait depends on the edge of the screen. SOFT: inside the screen 12 s, up to 14 deg past the edge 3 s, further 1.0 -> 0.5 s; more than 25 deg up/down 1.8 s.
