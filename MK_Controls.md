# Mouse & Keyboard Controls — MotorStorm: Arctic Edge (PC Recompilation)

Native mouse and keyboard controls are enabled by default alongside Port 1 controller support (you can switch seamlessly between mouse/keyboard and a gamepad at any time).

---

## 1. Menu & UI Controls

### Mouse
| Action | Input |
| :--- | :--- |
| **Highlight Option** | Move mouse cursor over any menu item |
| **Select / Confirm** | **Left-Click** on an option (or click anywhere on single-prompt screens such as *Press Start*, legal, or save/load prompts) |
| **Back / Cancel** | **Right-Click** |
| **Scroll Lists / Options** | **Mouse Wheel** Up / Down |

### Keyboard
| Action | Keys |
| :--- | :--- |
| **Navigate Menus** | `W` / `A` / `S` / `D` or **Arrow Keys** |
| **Select / Confirm** | `Enter` / `Numpad Enter` / `Space` / `X` *(also advances Press Start)* |
| **Back / Cancel** | `Escape` / `Backspace` / `C` |
| **Previous / Next Tab (`L1` / `R1`)** | `Q` / `Page Up` and `E` / `Page Down` |
| **Secondary (`Square` / `Triangle`)** | `Z` / `Numpad 0` (`Square`), `V` / `Numpad 1` (`Triangle`) |
| **Select (`Select`)** | `Tab` |

### Pause Menu Music Player (Top-Right Native Widget)

| Action | Input |
| :--- | :--- |
| **Previous / Next Song** | `Q` / `E`, `Left` / `Right` (`A` / `D`), Controller **D-Pad Left / Right** or **`L1` / `R1`** |
| **Mouse Click** | Click **`PREV`** or **`NEXT`** inside the top-right `NOW PLAYING` / `CUSTOM MUSIC` box |

- **Custom Soundtrack**: Place custom audio files in the **`Music`** folder next to the launcher (or choose any folder in the launcher's **Custom Music** card). Supports `.mp3`, `.flac`, `.ogg`, `.opus`, `.wav`, `.m4a`, `.aac`, `.wma`, `.aiff`, `.alac`, `.wv`, `.ape`, `.ac3`, `.dts`, `.mka`, `.mp4`, `.mkv`, `.webm`, `.dsf`, and more via FFmpeg, with **Mix with OST** or **Custom Only** playback modes.

---

## 2. In-Race Car Driving Controls

### Driving & Vehicle Actions
| Action | Keys | PS2 Equivalent |
| :--- | :--- | :--- |
| **Accelerate** | `W` or `Up Arrow` *(also `Right Shift` / `3`)* | `R2` |
| **Brake / Reverse** | `S` or `Down Arrow` *(also `1`)* | `L2` |
| **Steer Left / Right** | `A` / `D` or `Left` / `Right Arrow` | Left Stick X + D-Pad |
| **Boost** | `Left Shift` or `X` | `Cross` |
| **Handbrake / Drift** | `Space`, `Z`, or `Numpad 0` | `Square` |
| **Ram / Shunt Left** | `Q` or `Page Up` | `L1` |
| **Ram / Shunt Right** | `E` or `Page Down` | `R1` |
| **Change Camera View** | `C`, `V`, or `Numpad 1` | `Triangle` |
| **Look Back** | `B` | Right Stick Down / `R3` |
| **Horn / Secondary** | `H` or `F` | `Circle` |
| **Reset Vehicle** | `R` or `Tab` | `Select` |
| **Bike / ATV Air Pitch** | `Left Ctrl` (lean forward) / `Left Alt` (lean back) | Left Stick Y |
| **Pause / Resume Race** | `Escape` *(press to pause, press again to resume; `Enter` does not pause)* | `Start` |

> **Note**: Pressing `Escape` during a race opens the **Pause** menu instead of closing the game window.

### Car Camera Orbit (Mouse)
| Action | Input |
| :--- | :--- |
| **360° Left / Right Camera Orbit** | **Hold Right Mouse Button (RMB)** and move the mouse left or right |

- While holding **Right-Click**, the cursor is temporarily locked for smooth 360° orbit around your vehicle with terrain/cliff collision avoidance.
- Releasing **Right-Click** smoothly auto-centers the camera behind the vehicle once driving forward.

---

## 3. Window & Display Hotkeys

| Action | Keys |
| :--- | :--- |
| **Cycle Window Mode** *(Windowed / Borderless / Fullscreen)* | `F11` |
| **Toggle Fullscreen** | `Alt + Enter` |
| **Close Game** | `Alt + F4` or click the window **X** button |

---

## 4. Configuration & Tuning (Environment Variables)

| Variable | Default | Description |
| :--- | :--- | :--- |
| `MSAE_MENU_KM` | `1` | Enable (`1`) or disable (`0`) native mouse/keyboard menu hover, click, and wheel navigation. |
| `MSAE_CAM_ORBIT` | `1` | Enable (`1`) or disable (`0`) 360° camera orbit (both RMB mouse drag and controller Right-Stick). |
| `MSAE_MOUSE_ORBIT_SENS` | `0.0045` | Horizontal mouse orbit sensitivity in radians per pixel (clamped to `0.0005`–`0.03`). |
| `MSAE_MOUSE_ORBIT_INVERT` | `0` | Set to `1` to invert left/right mouse camera orbit direction. |
