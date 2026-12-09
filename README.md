# SIP Softphone

A simple, modern SIP softphone that works with any standard SIP server or
provider: FreePBX, Asterisk, 3CX, FreeSWITCH, FusionPBX, a hosted VoIP
service, and so on. No vendor cloud, no account sign-up.

Built with [Tauri](https://tauri.app) (Rust + web UI) on top of
[PJSIP](https://www.pjsip.org). Runs on macOS, Windows and Linux.

## Status

- Registers one account; makes and receives calls
- Mute, hold, DTMF keypad
- Blind transfer ("Transfer now") and attended transfer ("Ask first", then Connect)
- Call waiting: answer a second call, swap between them
- Recents (call history with missed-call badge) and contacts
- Seven ringtones on the selected speaker; the window comes forward on incoming calls
- Tray / menu bar icon with a missed-call dot; closing the window keeps the phone running
- Voicemail indicator: a badge with the new-message count from the PBX (SIP MWI); click it, or "Call voicemail" in the tray, to dial voicemail (set your system's voicemail number in Account; *97 is used if you leave it blank)
- Do Not Disturb (header moon or tray menu) and call forwarding; turned-away calls still show in Recents
- Password saved in the system keychain; signs in automatically at launch
- Click-to-dial: tel:, sip: and callto: links open the app with the number ready; press Call to dial
- Auto-answer for intercom/paging calls from your phone system (or all calls)
- BLF: contacts that are extensions show free / ringing / busy
- Optional global hotkeys (answer, hang up, mute) and open at login
- Microphone and speaker selection
- Updates itself: checks for new versions at startup and every few hours; Settings > Updates installs one and restarts

## Layout

| Path | What |
| --- | --- |
| `sipcore/` | Rust wrapper around PJSIP. `csrc/shim.c` is a small C layer over `pjsua`, `src/lib.rs` the safe Rust API. |
| `src-tauri/` | The desktop app: Tauri commands that call `sipcore`, and SIP events forwarded to the UI. |
| `ui/` | Plain HTML/CSS/JS front end (no build step). Opening `ui/index.html` in a browser shows a mock preview. |
| `scripts/` | Build PJSIP, run the app on each OS, the macOS installer, and the release script. |

## Downloads

Every push to `main` builds a Windows installer, a macOS disk image, and a Linux
.deb and AppImage on GitHub Actions and publishes them as a GitHub Release
(version `0.2.<run number>`). Install once from the Releases page; after that
the app finds new releases itself and installs them in place from
**Settings > Updates**. Builds from other branches are under **Artifacts** on
the Actions run.

### Installing on macOS

Open **Terminal** (press Cmd+Space, type "Terminal", press Return), paste this
line and press Return:

```bash
curl -fsSL https://github.com/jeremiahjohnston/sip-softphone/releases/latest/download/install-macos.sh | bash
```

It downloads the latest release into Applications and opens it. Run it again
any time to reinstall; normal updates come from inside the app.

This avoids the "SIP Softphone is damaged and can't be opened" message, which
macOS shows for apps downloaded in a browser that Apple hasn't notarized. The
app isn't notarized until the Apple secrets under
[macOS signing](#macos-signing) are set. If you used the .dmg from the
Releases page instead and see that message, run
`xattr -cr "/Applications/SIP Softphone.app"` once. Updates installed from
inside the app never need either.

### Installing on Windows

Download `SIP-Softphone_<version>_x64-setup.exe` from the Releases page and run
it. It installs for your user only, so it doesn't need an administrator.

The installer isn't code-signed yet, so Windows SmartScreen says "Windows
protected your PC". Click **More info**, then **Run anyway**. Updates
installed from inside the app don't ask again.

To have tel:, sip: and callto: links on web pages dial with this app, open
**Settings > Apps > Default apps**, search for **SIP Softphone** (or scroll to
"Choose defaults by link type"), and pick it for TEL, SIP and CALLTO. Windows
doesn't let an app make itself the default.

### Installing on Linux

Two downloads, both for 64-bit x86:

- **.deb** for Debian, Ubuntu, Mint, Pop!_OS and the like. It installs the
  libraries it needs and registers the app for call links:

  ```bash
  sudo apt install ./SIP-Softphone_<version>_amd64.deb
  ```

  Start it from the app menu, or run `sip-softphone`.

- **AppImage** for any other distribution. Make it executable and run it:

  ```bash
  chmod +x SIP-Softphone_<version>_amd64.AppImage
  ./SIP-Softphone_<version>_amd64.AppImage
  ```

  AppImages need FUSE 2. If it says "dlopen(): error loading libfuse.so.2",
  install it (`sudo apt install libfuse2t64` on Ubuntu 24.04 and later,
  `libfuse2` on older ones) or run it with `--appimage-extract-and-run`.
  The AppImage registers itself for call links the first time it runs.

Things that work differently on Linux:

- **Tray icon.** It uses the AppIndicator / StatusNotifier tray. KDE, Cinnamon,
  XFCE, MATE and Ubuntu's own desktop show it; plain GNOME (Fedora, Debian)
  needs the "AppIndicator and KStatusNotifierItem Support" extension. Clicking
  the icon opens its menu (use **Open SIP Softphone**), and the hover tooltip
  isn't shown. Closing the window hides the phone to the tray; if you can't
  see the tray, launch the app again to bring the window back. If the tray
  library (`libayatana-appindicator3-1`) is missing altogether, closing the
  window quits instead.
- **Global hotkeys** only work in an X11 (Xorg) session. Under Wayland, the
  default on current Ubuntu and Fedora, they only fire while the phone's
  window is focused; Settings shows a note when that's the case.
- **Audio** goes through ALSA. On PipeWire and PulseAudio desktops (nearly all
  of them) "System default" follows the microphone and speaker picked in the
  desktop's sound settings; that needs `pipewire-alsa` or the PulseAudio ALSA
  plugin (`libasound2-plugins`), which desktop installs have already.
- **Saved password** goes to the Secret Service keyring (GNOME Keyring or
  KWallet). Without one running, the app can't remember the password and says
  so when you register.
- **Updates** from inside the app replace the AppImage in place, or install
  the new .deb with `pkexec`, which asks for your password.

### Release setup

Releases need two things in the repository settings:

1. The secret `TAURI_SIGNING_PRIVATE_KEY`: the private key matching the
   `pubkey` in `src-tauri/tauri.conf.json`. The app only installs updates
   signed with it. Without the secret, builds still run but nothing is
   published. (`TAURI_SIGNING_PRIVATE_KEY_PASSWORD` too, if the key has one.)
2. Somewhere the app can download from without signing in: the updater fetches
   `https://github.com/<repo>/releases/latest/download/latest.json`, which only
   works for a public repository. To keep this repository private, create a
   public one for downloads, set the variable `RELEASE_REPO` to it
   (`owner/name`) and the secret `RELEASE_TOKEN` to a token that can create
   releases there.

### macOS signing

macOS only opens a downloaded app without warnings if it is signed with an
Apple Developer ID and notarized by Apple. That needs a paid Apple Developer
account (99 USD a year). Once the five secrets below are set, the macOS build
signs and notarizes the app itself, and the run's "macOS app" note ends with
`Gatekeeper: ... accepted ... source=Notarized Developer ID`.

1. **Join the Apple Developer Program.** Go to
   <https://developer.apple.com/programs/enroll/>, click **Start your
   enrollment**, sign in with your Apple Account, choose **Individual / Sole
   Proprietor** and pay. Approval can take a day or two.
2. **Make a certificate request on your Mac.** Open **Keychain Access**
   (Spotlight: "Keychain Access"). In the menu bar choose **Keychain Access >
   Certificate Assistant > Request a Certificate From a Certificate
   Authority...**. Enter your email and name, leave CA Email empty, pick
   **Saved to disk**, click **Continue** and save the file to the Desktop.
3. **Create the Developer ID certificate.** Go to
   <https://developer.apple.com/account/resources/certificates/list>, click
   **+**, choose **Developer ID Application**, click **Continue**, keep the
   **G2 Sub-CA** profile, upload the file from step 2, click **Continue**, then
   **Download**. Double-click the downloaded `.cer` file to add it to Keychain
   Access.
4. **Export it with its private key.** In Keychain Access select the **login**
   keychain and the **My Certificates** tab, right-click
   **Developer ID Application: <your name> (<team id>)** and choose
   **Export...**. Save as `Certificates.p12` on the Desktop and choose a
   password (this is `APPLE_CERTIFICATE_PASSWORD`).
5. **Copy the certificate as text.** In Terminal run
   `base64 -i ~/Desktop/Certificates.p12 | pbcopy`. The clipboard now holds
   `APPLE_CERTIFICATE`.
6. **Make an app-specific password** for notarization: at
   <https://account.apple.com> go to **Sign-In and Security > App-Specific
   Passwords**, click **+**, name it "sip-softphone" and copy the password
   (this is `APPLE_PASSWORD`).
7. **Find your Team ID** at <https://developer.apple.com/account> under
   **Membership details** (ten letters and digits; this is `APPLE_TEAM_ID`).
8. **Add the secrets.** On GitHub open this repository's **Settings > Secrets
   and variables > Actions** and click **New repository secret** for each:

   | Name | Value |
   | --- | --- |
   | `APPLE_CERTIFICATE` | the text from step 5 |
   | `APPLE_CERTIFICATE_PASSWORD` | the password from step 4 |
   | `APPLE_ID` | your Apple Account email |
   | `APPLE_PASSWORD` | the app-specific password from step 6 |
   | `APPLE_TEAM_ID` | the Team ID from step 7 |

   `APPLE_SIGNING_IDENTITY` is optional: the full certificate name, only needed
   if the build picks the wrong one.
9. Delete `Certificates.p12` and the request file from the Desktop, then push
   to `main` (or re-run the last build) to publish a notarized release.

The first update after switching to the Developer ID may ask for microphone
access once more, because macOS ties that permission to the app's signature.

## Building it yourself

### Windows

One-time setup:

1. Install [Git](https://git-scm.com/download/win).
2. Install [Visual Studio 2022 Build Tools](https://visualstudio.microsoft.com/visual-cpp-build-tools/) with **Desktop development with C++**.
3. Install Rust from [rustup.rs](https://rustup.rs) (default MSVC toolchain).
4. WebView2 is already on Windows 10/11.

Then, from this folder in PowerShell:

```powershell
powershell -ExecutionPolicy Bypass -File scripts\build-pjsip-windows.ps1   # once
powershell -ExecutionPolicy Bypass -File scripts\run-windows.ps1
```

### Linux (Debian/Ubuntu)

```bash
sudo apt install build-essential git pkg-config libasound2-dev libwebkit2gtk-4.1-dev \
  libayatana-appindicator3-dev librsvg2-dev libssl-dev libdbus-1-dev
curl https://sh.rustup.rs -sSf | sh    # once
scripts/build-pjsip-linux.sh           # once
scripts/run-linux.sh
```

### macOS

```bash
xcode-select --install                 # once
curl https://sh.rustup.rs -sSf | sh    # once
scripts/build-pjsip-macos.sh           # once
scripts/run-macos.sh
```

macOS will ask for microphone access on the first call.

## Testing without the UI

`sipcore` has a command-line smoke test:

```bash
PJSIP_DIR=... SIP_SERVER=pbx.lan SIP_USER=1001 SIP_PASS=secret SIP_DIAL=1002 \
  cargo run -p sipcore --example smoke
```

See the top of `sipcore/examples/smoke.rs` for the other options.

## Connecting to your phone system

- Enter the server, extension (or username) and password your phone system or
  provider gave you. UDP on port 5060 is the usual default; TCP is also
  available. TLS (and so SRTP-encrypted audio) isn't built in yet, so sign-in
  and calls are not encrypted on the network: use it on a network you trust or
  over a VPN.
- On FreePBX, use a **PJSIP** extension (Chan SIP also works).
- If you can call out but hear nothing, or calls drop after ~30 seconds, it's
  usually NAT or a firewall blocking the audio (RTP) ports, 10000-20000 on
  Asterisk-based systems by default.

## License

The code in this repository is under the [MIT License](LICENSE). The app links
[PJSIP](https://www.pjsip.org), which is licensed under the GNU GPL v2, so the
built installers as a whole are distributed under the GPL v2; the full source
for them is this repository plus PJSIP's.
