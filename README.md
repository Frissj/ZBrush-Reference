# Jef

By Samuel Frisby.

A ZBrush plugin (2023, 2025 and 2027) that keeps your reference images with the model. You load
up to six images per view across 40 CamView orientations, including the six axis
views, 45-degree three-quarter views, elevated and lowered views and rolled top and bottom views. **Right** and
**Left** name the direction a front-facing character looks on screen in each
profile. Jef shows the view's active image whenever you snap to it. Images added
while a model is on another view or turned freely wait for their assigned snap.
As you zoom,
pan and turn, the image stays lined up with the model.

You can show the references in two ways:

- **Classic** draws the image behind the model, like Image Plane.
- **PureRef** shows the images in a panel at the side of the canvas. With
  **Multiview** on, the panel shows two views at once, and **3D Auto Track**
  keeps the other view on the part of the model you're working on, at any
  angle and in perspective.

Jef draws into ZBrush's own canvas as ZBrush puts it on screen. You keep
sculpting as normal, and ZBrush's menus, gizmo and cursor stay on top.

## Install or update

> **Jef is in invitation-only testing.** Only people Samuel Frisby has invited to
> test it may install and use it (see [LICENSE](LICENSE), section 1(b)). It
> will be sold later. To ask about testing, email Frissj@icloud.com.

1. Download the `Jef-*.zip` file from the
   [release page](https://github.com/Frissj/ZBrush-Reference/releases/latest)
   and extract it.
2. Open ZBrush, choose **ZScript > Load** and select `Jef\Jef.txt`.

Jef appears in the **JEF** menu and installs itself for future starts.
Repeat these steps for each ZBrush version you use. To update, load
`Jef.txt` from the new release the same way.

On a shared PC that blocks installation, keep the extracted folder somewhere
you can access and load `Jef.txt` each time you start ZBrush. Your storage
location stays the same.

### Where Jef saves your work

All installed ZBrush versions share **H:\Jef**. About shows the active folder.
Jef checks your available quota before saving. The low-space warning appears
at **10 MB or less** and resets after available space rises above 10 MB.

If H: disconnects or a save will not fit, Jef saves locally in
**%LOCALAPPDATA%\Jef** and shows the location. A large file can trigger
local saving even with more than 10 MB free. The change of location is
reported separately from the low-space warning.

Jef retries H: every 15 seconds while running. Pending changes survive a
restart on the same PC. When local and H: files conflict, the newer edit
replaces the older one without a backup. If the dates tie or look unreliable
and the contents differ, Jef leaves both originals in place, uses the H: file
and shows a notice. An offline deletion skips a file that changed on H:.
Wait for recovery before switching PCs.
Files available only on H: still need a connection to open. This fallback
covers Jef data. ZBrush controls where the sculpt itself is saved.

- **Settings** holds hotkeys, preferences, the working board, the last board
  and project paths, and compatibility records.
- **Boards** holds board layouts, imported boards and snapshots for ZBrush
  projects and QuickSaves. Save As opens here. Choosing another location
  exports a layout and keeps the working copy in Boards.
- **Projects** holds reference selections, placement, masks and display settings.
- **Images** stores one copy of each unique image, identified by its SHA-256
  digest. Boards and reference slots can show different filenames for the same
  bytes. Removing a slot leaves the shared image available to other projects.
- **Registry** associates saved ZBrush files with their references and boards.

Jef copies missing settings from existing installations and older plugin
folders. Older boards and projects are adopted as you open them. Jef leaves
the original files intact. Logs and diagnostic captures stay local.

### Moving a sculpt through OneDrive

Save in ZBrush, then transfer just the `.zpr` file. On another university PC
using the same H: drive, open it normally. Jef checks the entire file in the
background when its path changes. Allow time for large files to finish
indexing before closing ZBrush on the first PC. No companion file is written
beside the sculpt. Jef does not modify the sculpt file.

For older projects, open the original once with its existing .jef or .jref
link present so Jef can register it before transfer. Keep the original link
for older plugin versions. The registry and images are separate from the
sculpt. A computer without access to the same storage needs a copy of the
whole Jef data folder, including Images and Registry.

### Older installations

Jef was called JRef before build 266. Installing it removes the old
`ZZ_JRef.zsc`, and the next time ZBrush starts it moves the old
`JRef_Data` settings into `Jef_Data`. Projects saved by JRef still open.

## Getting started

1. Press **Overlay** at any time, with or without a model. Without a model
   in Edit, the images show fitted to the document until one is. The first
   model in Edit doesn't resize them: they keep their size and place on
   screen and follow the camera from then on. Use **Auto Fit** or the gizmo
   to fit them to the model.
2. Open **JEF > Load References**, pick a view, and press **Add Images**.
   Select one or more files. Choose a numbered slot to set that view's active
   reference and see its preview. Auto Fit All and Match Point need a model
   in Edit.
3. If the image needs lining up, press **Move + Scale Gizmo** next to **Auto Persp**.
   Drag inside it to move it, and drag a corner or edge (or right-drag) to
   scale it. Click off the image or press Esc when you're done.
4. Load the other views the same way. Each one shows whenever you snap to its
   view.

## Controls

All controls are in the **JEF** menu, from the top:

| Control | What it does |
| --- | --- |
| Overlay / Overlay Off | Overlay shows the references and controls, with or without a model in Edit. **Overlay Off** hides the overlay. |
| Classic Mode / PureRef Mode / Board Mode | The display mode: the image behind the model, in a panel at the side, or a board of your own images in that panel. |
| Switch Mode | Goes between Classic Mode and PureRef Mode (from Board Mode, back to whichever of them you opened Board Mode from). |
| Board bar | Board only: along the bottom of the board, under the hotkeys. **Add Images** puts any number of images on the board. **Edit** puts a red cross at the top right of every image (click it to take the image off) and a blue corner at its bottom right (drag it to scale the image, the same both ways). Enter or Esc exits Edit. Alt-drag or middle-drag pans the board. ZBrush's menus show over the board, and a click on the board closes them, as a click anywhere off them does in ZBrush. **Ctrl+Z** over the board (Ctrl+Shift+Z or Ctrl+Y redoes) takes back adding, taking off, moving and scaling images and an import, up to 200 steps; loading a board starts its history again. **Save** (Ctrl+S) saves the board over its own file, and is faint when there is nothing to save; a board with no file yet asks for one. **Save As** (Ctrl+Shift+S) saves the board to a new `.jefboard` file (it suggests the next free number, `Board_02`, `Board_03` ..., and never saves over a file already there). The board's name shows at the left of the hotkeys' row, with an orange dot and "(unsaved)" while it has changes not saved. **Load Board** loads a saved board; if the board has changes you haven't saved, it asks first whether to save them, go on without saving, or cancel. It also loads **PureRef boards** (`.pur`, PureRef 1.x and 2.x): their images go onto the board where PureRef had them, at the same sizes (rotation and crops are not kept). Jef stores embedded images and available linked images in the shared image library. Save Board then saves it as a Jef board. **F** with the cursor over the board fits the view round all its images. **Maximize** / **Minimize** is the same as Board Widescreen. A saved board never changes after it is saved: what you change goes to Jef's working copy until you save it. Closing ZBrush with changes not saved asks first, as PureRef does: save them, close without, or keep ZBrush open. Changes not saved are not brought back: next time the board opens as it was last saved (empty if it was never saved). See [Boards and ZBrush projects](#boards-and-zbrush-projects). |
| Clear Board | Board only. Starts a new, empty board (a saved board's file is left as it is). On the board, drag an image to move it (it comes to the top); drag empty board, or middle drag anywhere, to move across it; the mouse wheel zooms it about the cursor. The board stays put when the camera moves. |
| Board Widescreen | Fills ZBrush's window, menus too (all but its title bar, so minimise, maximise and close stay reachable), with the board, or puts it back in the panel. From another mode it opens Board Mode, minimised; Board Mode always opens minimised. ZBrush's screensaver shows over it. |
| Auto Fit to Model | Classic only. Fits the current reference silhouette to the visible model, searching scale, position and rotation across the available CPU cores. Snap to the matching view first. It briefly returns to the zoom and position the image was loaded at, to fit against the whole model, then puts your view back, so it doesn't matter how far you're zoomed in. ZBrush's **Persp** is turned off while it fits, and back on afterwards if it was on. If Persp is on after Auto Fit or Auto Fit All, the result also shows the current shortcut and where to find Persp when Jef can verify its location. If the model still isn't mostly on screen there, it asks you to zoom out instead of guessing. Works best with a plain photo background. Calculates a fresh fit each time and keeps the result while the project is open. Manual edits save with the project. Turn on Move + Scale Gizmo and press Ctrl+Z to undo. |
| Swap Side | PureRef and Board, in Auto Fit's place. Moves the panel to the other side of the canvas. The panel covers ZBrush's Thumbnail View, and the navigation head and axis gizmo in the canvas's top-right corner, until you move the mouse over it. |
| Auto Persp | Each time you change mode, puts ZBrush's **Persp** back as you last had it in that mode. At first it's on in PureRef and off in Classic. |
| Move + Scale Gizmo | Classic only, next to Auto Persp. The centre square moves the reference, the arrows move it along one axis, the arms scale it, and the ring turns it. The corner handle scales evenly, or along each axis while holding Shift. Alt-drag pans the canvas while the gizmo stays active. Ctrl+Z undoes each placement on the active reference, and Ctrl+Shift+Z redoes it. Each reference keeps its own history during the session. Press Enter or Esc to finish. |
| Load References | Shows the six standard views. Expand **Additional Options** for all 40 CamView orientations with head thumbnails arranged in the original five rows, their image counts, numbered slots, the active filename and a preview. Choosing an image makes it active for that view in PureRef and Classic. **Add Images** accepts multiple files for the selected view. **Remove** removes its active image. **Auto Fit All** tries every loaded reference and reports the number that fitted successfully. Expand **Advanced Settings** for **Subject Mask**, **Reset Mask**, and **Match Point**. Each view holds up to six JPG, PNG, WebP, BMP, TIFF, GIF or PSD images. |
| Image Adjust | **Gamma** and **Saturation** adjust the reference images. **Model Opacity** lets the reference show through the model in Classic. **Placement Debug** controls the image's **Height**, **Width**, **X**, **Y** and **Turn**. Drag a slider to see the change live. |
| PureRef | **Multiview** (on by default) shows two views in the PureRef panel. **Zoom Out Scale PureRef** shows the panel's images that many times smaller than the model (default 2); **Smaller** and **Larger** step it. **3D Auto Track** (on by default) keeps the other view on the part you're looking at, with or without **Persp**. **Symmetry** (off by default) centres the views left to right on the middle of the model: a line along its X axis through the point you're looking at, halfway between where it enters and leaves the model, blended in as the camera faces front or back. |
| About + Hotkeys | The running build, and a table of Jef's hotkeys you can change. |
| Reset | Snaps to the Front view lined up with its image. Also resets Gamma, Saturation, Model Opacity (0.75), the PureRef panel's width (35% of the canvas) and zoom (2), and every image's size and position. Asks first, since it can't be undone. |

### The PureRef panel

Drag the vertical border between the panel and the model to resize the panel.
Jef remembers the width as a share of the canvas for each project. **Swap Side**
keeps that width. Board Mode has its own fixed width.

With Multiview off the panel shows the view you're snapped to, including the
add slot if the view is empty. When the camera turns freely it can show the
last reference that was active.
With Multiview on, the upper cell follows camera snaps. If that view is already
lower, the two cells swap. Use the arrows to browse between snaps.
The panel fades while the mouse is over it, and stays faded through a camera
move that started there. Its buttons show only while the mouse is over it:

- **Multiview**, **Ã¢Ë†â€™**, and **+** are centred at the bottom.
- **Up and down arrows** cycle the images assigned to the displayed view.
  When there is room for another image, the cycle includes a blank slot
  with the view's name and an **Add to Front**-style button. The button
  adds to the named view even when the camera is facing a different way.
  PureRef and Classic share the active image for each view.
- **Left and right arrows** cycle through all 40 orientations.
  They skip views without images and the view in the other cell, then show
  **Add to Current View** as the last slot before wrapping.
- **Auto Fit, the view name and a trash can** appear at the top of each image.
  The magnifying glass fits that reference to the model and returns the camera
  to its previous view. The trash can removes the active image from that view.
- **Add to Current View** in an empty place, to load an image for the view you're
  snapped to. It is greyed, with the reason under it, while the camera is on
  no view. The image then shows in the place you clicked.

With no image in any view, the arrows and the Ã¢Ë†â€™ and + are greyed.

## Hotkeys

| Keys | Does |
| --- | --- |
| Ctrl+Alt+O | Overlay |
| Ctrl+Alt+Shift+O | Overlay Off |
| Ctrl+Alt+C | Classic Mode |
| Ctrl+Alt+P | PureRef Mode |
| Ctrl+Alt+W | Swap Side |
| Ctrl+Alt+A | Move + Scale Gizmo |
| Ctrl+Alt+F | Auto Fit to Model |
| Ctrl+Alt+M | Multiview |
| Ctrl+Alt+L | Add to Current View |
| Shift+W | Switch Mode |
| Shift+E | Board Widescreen |

To change one, open **About + Hotkeys**, click its hotkey, press the new
keys, then Enter to set it (Esc cancels, Backspace sets none). A key another
Jef control had moves to the new one. **Defaults** puts Jef's back. Jef keeps
them in `Settings\hotkeys.txt` and sets them every time ZBrush starts. Until
you change one there, Jef only sets its default on a control that has no
hotkey or still uses a previous Jef default. Other bindings assigned the
ZBrush way (Ctrl+Alt+click) stay.

- **Taken keys show in red.** A key that a ZBrush button (or another
  plugin's) also uses is red in the table, with that button's name under it,
  and the popup warns as soon as you press it (Enter still sets it). Jef
  checks closed palettes and warns about the canvas layer gesture on the
  UK apostrophe and US grave-accent key.
- **Two keys:** hold one key and press another (for example F then G) to set
  a two-key hotkey, shown as F+G. Keep F held while you confirm and select
  another row to set a different F shortcut. The same works with held
  modifiers such as Shift and Ctrl. If you release F without pressing G
  during normal use, its single-key Jef shortcut or its usual ZBrush action runs.
- **Held keys:** a hotkey with Ctrl, Alt or Shift works again each time you
  press its key while still holding them, as Ctrl+C does in Windows.
- Jef's hotkeys leave alone what you type into ZBrush (a text box, a value,
  a popup that takes keys), and a hotkey whose control is hidden in the
  current mode leaves its key to ZBrush.

## Projects

Auto Fit uses the loaded photo and ZBrush's current canvas depth directly;
it does not need Python, an exported OBJ, or intermediate `.npy` files. It
fits a uniform image scale, position and turn. It does not perform 3D ICP or
match internal facial landmarks. Busy backgrounds, different crops and
different model/photo silhouettes may need manual adjustment. A failed fit
leaves the previous placement in place and shows a short explanation.

The first reference starts a project in **Projects**. Its image files live in
**Images**, shared with other references and boards.

### Boards and ZBrush projects

Save As and incremental saves made in ZBrush keep the current references
and get separate board snapshots. QuickSave records the board for both the
QuickSave and the open project. If you have unsaved board changes when
opening another sculpt, Jef asks before replacing them.

Jef can match an unchanged copy even after a move or rename. An unrelated
file with a similar name has no association. A changed file saved outside
Jef has to be associated again if its contents are new. If two identical
files have different boards, their registered paths distinguish them.
A new copy with identical bytes uses the most recently indexed association.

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

Lightbox, ZBrush's tooltips and some menus (Layer) are see-through, and
their blend can land exactly on the canvas's colour, so Jef reads from
ZBrush where each of them is while it shows, and leaves that whole
rectangle as ZBrush drew it.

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

Jef is fully compatible with **ZBrush 2023** (2023.1.1), **ZBrush 2025**
(2025.3) and **ZBrush 2027** (2027.1), and is tested on all three. It holds
no fixed addresses: it finds ZBrush's data in ZBrush's own code, listed in
`dll\ZbNative.h`, by what the instructions do (load this global, then read
a float at that offset from it), not by their bytes. A small instruction
decoder (`dll\ZbDecode.h`) reads them, so a ZBrush built another way (2027's
AVX instructions, other registers) still matches. A finding counts only
where what it means checks out (a global it loads lies in ZBrush's data; a
function it calls starts where ZBrush's function table says a function
does; three reads of x, y and z are 4 bytes apart), and is used only when
every finding gives the same answer. Field offsets that moved between
versions (the camera block, the composite image, the layers) are read from
the instructions that use them, and Jef checks that what it reads through
them is sane before using it.

The first time a Jef build starts in a ZBrush version, it runs its
**Compatibility Check** (also in **About + Hotkeys**) and opens it only if
something failed: each of ZBrush's parts Jef needs, whether it was found,
and what doesn't work without it. `dll\test\NativeScan` runs the same
lookups over a `ZBrush.exe` on disk without starting ZBrush.

ZBrush 2022.0.6 has also been checked: every pattern matches, and its
camera block sits 0xA8 lower (position 0x7B0, scale 0x7C8, rotation 0x808).
The rotation is read 0x40 after the scale, and is used only if it is a
rotation times a uniform scale.

On a ZBrush it can't read, Overlay says so and `nav_log.txt` gets the
ZBrush version and every pattern that didn't match; nothing else is
affected, and ZBrush's code is never changed.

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
- If Overlay says this ZBrush is not one Jef can read, open **About +
  Hotkeys > Compatibility Check** and send it with `nav_log.txt`.
- Known limit: Model Opacity shows the reference through the model only where
  nothing of ZBrush's is drawn over it, so a menu over the model hides the
  reference there, as it hides the model.

## License

Copyright (c) 2026 Samuel Frisby. All rights reserved.

Jef is commercial software. While it is in testing, people Samuel Frisby has
invited may use it free until he ends the testing. Individuals and organisations
(including businesses, schools, universities and charities) may purchase licences
for personal, educational or commercial work, with one designated user per
licence. Organisations may manage installations for their users and permanently
reassign a licence to another of their staff members, contractors, students or
volunteers under the licence terms.
Unauthorised copying, sharing, resale and modification are prohibited.
See [LICENSE](LICENSE) for the full terms.
