Game profiles that upstream nxnative does not have yet, made on the phone by NXnativeiOS (it surveys the game and writes a provisional profile). Each folder is copied
into upstream's dm/games by ci/prepare_upstream.sh and the "Player shells" workflow, so the app lists the game as supported and a player shell is built for it.

## My profiles (made on the phone, kept here to edit)

Every folder under `profiles/` is one of these. Edit the files here and run "Player shells" again; the phone picks up the new profile and player on its next build.
Memory numbers (`app_pool`, `mem_alias`) are compiled into the player, so changing them needs a Player shells run.

| Game | Title ID | Status | Notes |
|---|---|---|---|
| Lorelei and the Laser Eyes | 01009F701688E000 | Works on device (2026-12-09) | `app_pool 0x80000000` (2 GB). The default 3.21 GB pool ran the alias region out 1.3 s into the first scene |
