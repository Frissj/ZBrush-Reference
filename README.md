# Jef

A ZBrush 2023 plugin that keeps your reference images with the model. You load
one image per view (Front, Back, Right, Left, Top, Bottom), and Jef shows the
right one whenever you snap to that view. As you zoom, pan and turn, the image
stays lined up with the model.

You can show the references in two ways:

- **Classic** draws the image behind the model, like Image Plane.
- **PureRef** shows the images in a panel at the side of the canvas. With
  **Multiview** on, the panel shows two views at once, and **3D Auto Track**
  keeps the other view on the part of the model you're working on, at any
  angle and in perspective.

Jef draws into ZBrush's own canvas as ZBrush puts it on screen. You keep
sculpting as normal, and ZBrush's menus, gizmo and cursor stay on top.

## Install

Jef needs ZBrush 2023 on Windows 10 or 11. Nothing needs building.

1. Download `Jef-buildN.zip` from the
   [latest release](https://github.com/Frissj/ZBrush-Reference/releases/latest)
   and unzip it anywhere.
2. In ZBrush 2023, go to **ZScript > Load** and pick `Jef\Jef.txt`.
3. That's it. Jef copies itself into `ZStartup\ZPlugs64` (as `ZZ_Jef.zsc`,
   with its `Jef_Data` folder). From then on it loads every time ZBrush
   starts, in the **JEF** menu. You can delete the unzipped folder.

To update, load `Jef.txt` from a newer release the same way. If `ZPlugs64`
can't be written without admin rights, Jef keeps its log and settings in
`C:\Users\Public\Documents\Jef` instead.

Jef was called JRef before build 266. Installing it removes the old
`ZZ_JRef.zsc`, and the next time ZBrush starts it moves the old
`JRef_Data` settings into `Jef_Data`. Projects saved by JRef still open.

## Getting started

1. Put the model in Edit mode and press **Overlay**. Jef finds the canvas.
2. Snap to a view, for example Front, open **JEF > Load Images** and press
   **Add to Current** (or **Load Front**) to pick the image. It appears behind
   the model.
3. If the image needs lining up, press **Image Adjust > Move + Scale Gizmo**.
   Drag inside it to move it, and drag a corner or edge (or right-drag) to
   scale it. Click off the image or press Esc when you're done.
4. Load the other views the same way. Each one shows whenever you snap to its
   view.

## Controls

All controls are in the **JEF** menu, from the top:

| Control | What it does |
| --- | --- |
| Overlay / Overlay Off | Turns the overlay on, or hides it. |
| Classic Mode / PureRef Mode | The display mode: the image behind the model, or in a panel at the side. |
| Auto Fit to Model | Classic only. Fits the current reference silhouette to the visible model, searching scale, position and rotation across the available CPU cores. Snap to the matching view first. It briefly returns to the zoom and position the image was loaded at, to fit against the whole model, then puts your view back, so it doesn't matter how far you're zoomed in. If the model still isn't mostly on screen there, it asks you to zoom out instead of guessing. Works best with a plain photo background. Saves the placement with the project; turn on Move + Scale Gizmo and press Ctrl+Z to undo. |
| Swap Side | PureRef only, in Auto Fit's place. Moves the panel to the other side of the canvas. The panel covers ZBrush's Thumbnail View, and the navigation head and axis gizmo in the canvas's top-right corner, until you move the mouse over it. |
| Auto Persp | Each time you change mode, puts ZBrush's **Persp** back as you last had it in that mode. At first it's on in PureRef and off in Classic. |
| Reset | Snaps to the Front view lined up with its image. Also resets Gamma, Saturation and every image's size and position. Asks first, since it can't be undone. |
| Load Images | **Add to Current** loads an image for the view the camera is snapped to now, replacing the one it has (snap first). Below it, **Load** and **Remove** each view's image; the trash can (Remove) shows only once a view has an image. |
| Image Adjust | **Move + Scale Gizmo** (Classic only) moves, scales and turns the current image to line it up with the model: the centre square moves it, the arrows past the scale handles move it along one axis, the arms scale it (the corner handle evenly, or each way with Shift) and the ring turns it. Press Esc to complete. **Gamma** and **Saturation** of the images; **Model Opacity** lets the reference show through the model in Classic. **Placement Debug** holds the current image's **Height**, **Width**, **X**, **Y** and **Turn** as numbers. |
| Multiview | **Multiview** (on by default) shows two views in the PureRef panel. **Zoom Out Scale PureRef** shows the panel's images that many times smaller than the model (default 2). **3D Auto Track** (on by default) keeps the other view on the part you're looking at, with or without **Persp**. **Symmetry** (on by default) centres the views left to right on the middle of the model: a line along its X axis through the point you're looking at, halfway between where it enters and leaves the model. |
| Upper Image / Lower Image | Which views Multiview shows, top and bottom. |
| About + Hotkeys | The running build, and a table of Jef's hotkeys you can change. |

## Hotkeys

| Keys | Does |
| --- | --- |
| Ctrl+Alt+O | Overlay |
| Ctrl+Alt+Shift+O | Overlay Off |
| Ctrl+Alt+C | Classic Mode |
| Ctrl+Alt+P | PureRef Mode |
| Ctrl+Alt+S | Swap Side |
| Ctrl+Alt+A | Move + Scale Gizmo |
| Ctrl+Alt+F | Auto Fit to Model |
| Ctrl+Alt+M | Multiview |
| Ctrl+Alt+L | Add to Current |

To change one, open **About + Hotkeys**, click its hotkey, press the new
keys, then Enter to set it (Esc cancels, Backspace sets none). A key another
Jef control had moves to the new one. **Defaults** puts Jef's back. Jef keeps
them in `Jef_Data\hotkeys.txt` and sets them every time ZBrush starts. Until
you change one there, Jef only sets its default on a control that has no
hotkey, so one assigned the ZBrush way (Ctrl+Alt+click) stays.
## Projects

Auto Fit uses the loaded photo and ZBrush's current canvas depth directly;
it does not need Python, an exported OBJ, or intermediate `.npy` files. It
fits a uniform image scale, position and turn. It does not perform 3D ICP or
match internal facial landmarks. Busy backgrounds, different crops and
different model/photo silhouettes may need manual adjustment. A failed fit
leaves the previous placement in place and shows a short explanation.

The first image you load starts a project: a `Jef` folder next to that image.
It holds copies of the images, each view's outline and your settings. You can
move the folder or copy it to another computer, then open it with
**Project > Open Project**.

Jef also watches ZBrush open and save `.zpr` files. When you save a ZBrush
project, Jef writes a `.jef` link file next to it. Opening that ZBrush
project again, on any computer, reopens its references. A ZBrush project with
no link opens with no references.

## How the overlay works

Jef works inside ZBrush rather than over it. ZBrush draws its whole
interface, canvas included, into one image and puts the parts that changed on
screen. Jef takes over that last step: it copies each part ZBrush puts on
screen, draws the reference into the copy where the canvas shows, and puts
the copy on screen instead. ZBrush's own image is never changed, and nothing
of ZBrush's code is patched.

On the canvas, Jef compares each pixel with the canvas ZBrush rendered. A
pixel that matches is the canvas: the empty background (where ZBrush's depth
is empty) gets the reference, and the model gets it at Model Opacity. A pixel
that doesn't match is something ZBrush drew over the canvas (a menu, a
popup, the view gizmo, the cursor) and is always left as it is, in every mode.

Jef reads ZBrush's camera (zoom, pan and rotation), its canvas zoom and
position, its depth and its Persp setting directly from ZBrush's own data.

## How 3D Auto Track works

Each time ZBrush finishes drawing a frame and the camera has been still for a
moment, Jef keeps the frame's depth as 3D points. It builds those up from
every angle you look from. To place the other view, it takes the surface under
the middle of your work area, from those points, and goes half the part's
thickness into the model. So the side view shows the same part of the model as
the main view, even when you've turned to an angle with no reference image.

## ZBrush versions

Jef's overlay is built and tested on **ZBrush 2023.1.1**. It holds no
fixed addresses: it finds ZBrush's data by patterns in ZBrush's own code
(found with IDA, listed in `dll\ZbNative.h`), searching only ZBrush's code
as its function table describes it. A pattern counts only where what it
means checks out (a global it loads lies in ZBrush's data; a function it
calls starts where ZBrush's function table says a function does; three
reads of x, y and z are 4 bytes apart). A pattern is used only when every
match that checks out gives the same answer; if none does, or they
disagree, it is not used. Some field offsets (the view, the camera's
position and scale) are read from the instructions that use them; the
rest are 2023.1.1's, and Jef checks that what it reads through them is
sane before using it.

ZBrush 2022.0.6 has also been checked: every pattern matches, and its
camera block sits 0xA8 lower (position 0x7B0, scale 0x7C8, rotation 0x808).
The rotation is read 0x40 after the scale, and is used only if it is a
rotation times a uniform scale.

On a ZBrush it can't read, Overlay says so and `nav_log.txt` gets the
ZBrush version and every pattern that didn't match; nothing else is
affected, and ZBrush's code is never changed. Projects work on any ZBrush
2023.

## Building the DLL

Only needed if you change the source: the releases and the repo come with the
DLL built. The overlay, camera tracking and project watching live in
`Jef_Data\Jef64.dll`, built from `dll\ReferenceScaler.cpp` and
`dll\ZbNative.h` (where Jef reads ZBrush's data). To build it you
need Visual Studio 2026 (x64 C++ tools):

```bash
cmd //c "dll\\build.bat"
```

That writes `Jef_Data\Jef64.dll` and `Jef_Data\build.txt`. The build number
is `kDllBuild` in the source, and `zrsBuild`/`zrsDllBuild` in `Jef.txt`. Bump
all three together. The plugin refuses a DLL whose build doesn't match. A
copy installed from this folder updates itself when ZBrush starts and finds a
newer build here.

## Troubleshooting

- Jef writes a log to `Jef_Data\nav_log.txt` next to the installed DLL. It
  records whether it found ZBrush's data (the `native:` line), view snaps,
  Auto Fit and each project it opened.
- **About + Hotkeys** shows which build is running and whether the DLL loaded.
- If Overlay says this ZBrush is not one Jef can read, check that ZBrush is
  2023.1.1 and send `nav_log.txt`.
- Known limit: Model Opacity shows the reference through the model only where
  nothing of ZBrush's is drawn over it, so a menu over the model hides the
  reference there, as it hides the model.

## License

See [LICENSE](LICENSE).
