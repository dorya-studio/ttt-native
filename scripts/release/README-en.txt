SPDX-License-Identifier: GPL-3.0-or-later (this line is removed in the release)
TTT-Native @VERSION@ - plays your Tekken Tag Tournament (PS2) disc natively on this computer

This archive holds no part of the game. On the first run, the game's code is translated and
compiled on this computer from an image of your own disc (about a minute; up to 3 on older
computers). Nothing else needs to be installed.

Tekken Tag Tournament is a trademark of Bandai Namco Entertainment Inc. This project is not
affiliated with or endorsed by Bandai Namco.

What you need
- An image of the Korean disc of Tekken Tag Tournament (SCPS-56002, version 1.01), made from your
  own disc: an .iso file (or .bin/.cue). The US and Japanese discs are not supported yet.
- Windows: Windows 10/11 64-bit, a Direct3D 11 GPU.
- macOS: an Apple silicon Mac (M1 or later), macOS 14 or later.

Getting started
1. Extract the archive into a folder (Windows: a folder you can write to, e.g. under Documents).
2. Start it:
   Windows: double-click TTT.bat (single play only: TTT-single.bat).
   macOS: double-click TTT.command (single play only: TTT-single.command).
3. On the setup screen pick your disc image and press Enter. If it is not listed, drag the image
   file onto the window or paste its path (Ctrl+V, Cmd+V on a Mac). These folders are searched:
   Downloads, Desktop, Documents, your home folder, the program's folder, the folder above it,
   and a folder named "game" in either (e.g. put the image in game\ next to TTT.bat).
4. When translation and compilation finish (about a minute) the game starts by itself. Later runs
   start at once. After an update of TTT-Native the game is built again by itself from the same
   image, if it is still where it was.

Another disc (e.g. the US one) or a modified image is refused on the setup screen with the reason.

First launch on macOS (the program is not signed by Apple)
- macOS 15 or later: double-click TTT.command; when macOS says it cannot be opened, click Done,
  open System Settings -> Privacy & Security, scroll down to "TTT.command was blocked" and click
  Open Anyway, then confirm. (macOS 14: right-click TTT.command -> Open -> Open.)
- Or, in Terminal, once:  xattr -dr com.apple.quarantine <the extracted folder>
  (type "xattr -dr com.apple.quarantine " and drag the folder onto the Terminal window).
- One approval is enough: TTT.command clears the block from the rest of the folder (rt-boot,
  ttt-broker, the toolchain) by itself.
- TTT.command runs in a Terminal window that stays open while you play. Leave it open: closing
  it quits the game. Once you quit the game, that window can be closed.

First launch on Windows
- SmartScreen may say "Windows protected your PC": click More info, then Run anyway.
- When you first play online, Windows Firewall asks whether rt-boot may use the network: allow it
  (private networks are enough on a LAN; also public networks for play over the internet).
  ttt-broker.exe asks the same when you start it.

Controls (keyboard and any gamepad together are pad 1; also on the launcher's Controls page, F1)
  PS2 button          Keyboard              Gamepad (Xbox layout)
  Directions          W A S D or arrows     D-pad or left stick
  Square  (left punch)   J                  X
  Triangle (right punch) I                  Y
  Cross   (left kick)    K                  A
  Circle  (right kick)   L                  B
  L1 / R1             U / O                 LB / RB
  L2 / R2             H / ;                 LT / RT
  Start               Enter                 Start
  Select              Backspace             Back / View
  Pause menu          Esc                   Guide
- Full screen on or off: F11 (also Cmd+Ctrl+F on a Mac, Alt+Enter on Windows). The launcher's
  Settings -> Display sets how the game starts.
- Esc in single play opens a pause menu: Resume, Return to Launcher, Quit. Online, Esc asks
  whether to leave the match.
- The game's own Options menu can change what each button does in a fight.
- The game shows its own Korean text in places (for example the notice about screen capture and
  the memory card when it starts): that is the disc's own text and is expected. It moves on by
  itself, or press Start (Enter).

Playing online
- One of you runs the broker: a small program that introduces the two players to each other.
  There is no public broker; you host your own. It is in this folder: ttt-broker (macOS:
  double-click it, or run ./ttt-broker in Terminal) or ttt-broker.exe (Windows). Leave its window
  open while you play; it prints the address the others type.
- Same network (LAN): the others enter the broker computer's local address (the one ttt-broker
  prints, such as 192.168.x.y). Nothing else to set up.
- Over the internet: only the computer running ttt-broker needs a change: on its router, forward
  UDP port 47700 to that computer. The others enter the router's public address (search "what is
  my IP" on the broker computer). Players behind ordinary home routers need no setup: the broker
  tells each side the other's address and the two connect directly (the room screen says "Direct
  link"). When that fails within about 3 seconds (some mobile, office or carrier networks), the
  broker relays the match's small input messages instead ("Relayed by the broker"): it still
  works, with extra delay that grows with the distance to the broker.
- Privacy: the two players see each other's public IP address, and every player sees the broker
  computer's address. Play with people you trust.
- Then: TTT.bat / TTT.command -> Online Versus, enter the broker's address and a nickname,
  Connect. One player creates a room (Square or C), the other joins it (Enter), both press Ready.
- A room is "Best of 5" (first to 3 round wins) unless its creator, still alone in it, changes the
  Rounds item to "Best of 3" (first to 2) with up/down; both games then play that match length.
- Both players need the same TTT-Native version and the same disc (Korean v1.01).
- If it says "No answer from the broker": check the address, that ttt-broker is running, and that
  UDP port 47700 is open (forwarded) on the broker's side and allowed by its firewall.

Where files go
- Windows: data\ in the extracted folder (the game module data\module, the memory card
  data\card; logs in logs\).
- macOS: ~/Library/Application Support/TTT-Native (module, card); logs in ~/Library/Logs/TTT-Native.
- The launcher's settings: online.ini in the program's folder.
- The module in data\module was made from your disc: do not give it to anyone.
- To build it again, delete the module folder and start: the setup screen comes back.
- From the command line: rt-boot --setup <image path>

Optional
- The HD pack (upscaled textures and a sharper HUD font, a separate download:
  https://archive.org/details/ttt-native-hd-pack): copy its "pack" and "hudfont" folders
  next to TTT.command / TTT.bat; they are used automatically. Elsewhere: set PACK=<pack folder>
  and HUDFONT=<hudfont folder> before starting.
- SCALE (window size, default 2), FULLSCREEN=0/1 (default: the launcher's Display setting),
  UPSCALE (default auto).

Third-party software and licences: NOTICE.txt, LICENSE.txt (GPL-3.0-or-later), toolchain/LICENSE.TXT (LLVM).
