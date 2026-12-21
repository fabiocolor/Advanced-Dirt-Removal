# Advanced Dirt Removal 2.3: user guide

Advanced Dirt Removal is one OFX effect. It looks for dirt, dust and sparkle
that appear in a single frame and fills them from the neighbouring frames. So it
masks damage with picture from nearby frames; it doesn't invent detail. It also
has ways to give back detail that shouldn't have been repaired (the recovery
mask and auto recovery), and views to check what changed.

- [Adding the effect](#adding-the-effect)
  - [Clean at the original frame rate](#clean-at-the-original-frame-rate)
  - [Repeated frames](#repeated-frames)
- [Input encoding](#input-encoding)
- [Cleaning controls](#cleaning-controls)
- [Recovery](#recovery)
- [Views](#views)
- [Diagnostics, speed and limits](#diagnostics-speed-and-limits)
- [Host notes](#host-notes)
- [Upgrading from 1.x](#upgrading-from-1x)

## Adding the effect

The effect is **Advanced Dirt Removal** in the **FabioColor** group. It has
three inputs: **Source** (the clip), an optional **Mask** and an optional
**Additional source** ([below](#a-processed-export-and-its-original)).

- **DaVinci Resolve:** on the Fusion page, Add Tool → OpenFX → FabioColor →
  Advanced Dirt Removal, then connect `MediaIn → Advanced Dirt Removal →
  MediaOut`. On the Color and Edit pages, drag it from the OpenFX library onto
  a node or clip. You can paint directly in the effect's viewer
  ([Painting in Resolve](#painting-in-resolve)), or connect a Mask Paint,
  Magic Mask or any mask tool to the mask input.
- **Nuke:** Tab → "Advanced Dirt Removal". Input 1 is the source; connect a
  roto, paint or shape node to the Mask input.
- **Other OFX hosts:** look for the FabioColor group.

Give the effect the complete, unedited shot. It uses the two frames before and
the two after the frame being repaired. It also plays the shot through from its
first frame, so the first render of a shot takes longer than later ones.
The effect needs whole frames of 256 to 16,384 pixels per side. It works on the
RGB values as the host delivers them (float, half or 16-bit) and copies alpha
through unchanged.

### Clean at the original frame rate

Clean footage at its original frame rate, then convert it to the frame rate
used for editing. A conversion that repeats frames, such as 18 fps film turned
into 24 fps, puts an identical copy next to every fourth frame. The effect finds
dirt by comparing each frame with its neighbours, so a speck that appears in
both copies looks like part of the picture and is left. Only the frames without
a copy are cleaned, and on playback the dirt flickers on and off, so the export
can look as if it was not cleaned at all.

In DaVinci Resolve, a clip at its scan rate (for example 18 fps for much
Super 8 film) can go straight onto a 24 fps timeline. Resolve repeats its
frames after the effect, and the effect cleans each film frame from the film
frames around it, so every copy is clean. This takes about four times longer
than cleaning on a timeline at the clip's own frame rate, which is still the
fastest way. If only a converted file is available, remove the repeated frames
before cleaning, or use **Repeated frames** (below).

### Repeated frames

**Repeated frames** (Cleaning page) cleans a clip that already repeats its film
frames, in one pass, on a timeline at the higher frame rate. The effect works on
the distinct film frames only: it finds the dirt on each film frame by comparing
it with the neighbouring *film* frames, and every copy of a film frame gets
exactly the same cleaned picture, byte for byte, so the copies cannot flicker.
The result is the same as removing the copies, cleaning, and repeating the
cleaned frames again.

| Control | Default | What it does |
| --- | --- | --- |
| Repeated frames | Off | **Off**: every frame is a different picture. **Every N frames**: each film frame appears N times in a row (12 fps on 24 is 2). **Detect**: finds the copies automatically by comparing each frame with the one before it, for uneven patterns such as 16 fps on 24 (2, 1, 2, 1, ...), 18 fps on 24 (2, 1, 1, ...) and optical holds up to 8 frames. |
| Copies per frame | 2 | Every N frames: how many times each film frame appears (2 to 8). |
| First new frame | 0 | Every N frames: the frame of the shot (counting from 0) where the first complete group of copies starts. 0 when the shot starts on a new film frame. |
| Copy tolerance (%) | 0 | Detect: the largest average difference between a frame and the one before it for the two to count as copies. 0 finds it automatically from the shot. Raise it only for compressed footage whose copies differ slightly. |

- **Detect** reads every frame of the shot once, before the first frame is
  cleaned, to find the copies; the diagnostic log lists the groups it found
  (for example `48 distinct of 64 frames; groups 2,1,1,2,1,1,...`). Changing the
  shot or the tolerance looks again. The groups are saved with the project, so
  reopening it does not compare the shot again.
- In DaVinci Resolve, choosing **Detect** (or changing **Copy tolerance**)
  compares the shot straight away, with a progress panel and **Cancel**. If
  Resolve could only reach the shot while rendering and could not supply all
  of it, the viewer shows a warning and copies are treated as **Off**: set
  **Repeated frames** to **Off** and back to **Detect**.
- A copy always shows the cleaned picture of the first frame of its group. If
  the copies are not identical in the source (a compressed file), the other
  copies are replaced by that picture too.
- Paint on any copy: a stroke applies to the whole group. Auto recovery uses the
  neighbouring film frames as well.
- Repeated frames work with **Clean this clip**; set them to **Off** to use an
  additional or prepared source.

## Input encoding

The first control. Pick what the values entering the effect are:

- **Video** (default): values as delivered, for video and footage already
  converted for viewing. The effect cleans them directly.
- **Cineon log:** Cineon-encoded film scans (black 95, white 685, film gamma
  0.6). The effect converts to linear, cleans in linear with an extended range,
  converts only its *change* back to log and adds it to the original log values.
  Pixels it does not repair keep their exact original values; the output stays
  in Cineon log.

## Cleaning controls

The inspector starts with **Input encoding**, **View**, and a short **Cleaning**
group holding the four controls used on almost every shot. Rarely changed expert
options live in **Advanced cleaning** (collapsed by default).

Start with the defaults. If real detail is being removed, turn on **Detail guard
(high frequency)**, lower **Sensitivity**, or raise **Motion guard**. If dirt
remains, raise **Sensitivity** or switch **Analyse** to **RGB**.

| Control | Default | What it does |
| --- | --- | --- |
| **Cleaning** | | |
| Sensitivity | 0.75 | How aggressively temporary spots are treated as dirt (0 to 1). Raise if dirt remains; lower if real detail is touched. |
| Motion guard | 0.25 | Protect moving detail from being mistaken for dirt (0 to 1). Higher protects more and cleans less in motion. |
| Detail guard (high frequency) | off | Fast automatic detail protection: checks repaired spots in high frequency against the previous and next frames of the same shot and puts back real grain, edges and highlights. Works live with no pre-calculation. Leave off on stain-damaged colour negative, where it can give back one-frame colour stains. Off renders exactly as before. |
| Analyse | Luma | Luma finds spots in brightness; RGB also finds spots that differ only in colour. |
| **Advanced cleaning** | | |
| Remove dark spots | on | Repair spots darker than their surroundings (dust on a print, emulsion specks). |
| Remove light spots | on | Repair spots brighter than their surroundings (dirt on a negative, scratches through to the base). |
| Repair amount | 1.0 | How strongly detected spots are replaced from neighbouring frames (0 to 2). |
| Blend repairs | on | Soften the edges of repairs so they blend with grain. |
| Blend amount | 0.5 | How much repair edges are softened (0 to 1). |
| Extra sensitivity | off | For heavily damaged material: drops detail preservation wherever enough neighbouring frames agree. Can remove real detail. |
| Analysis detail | 0.5 | Balance of fine against coarse analysis when separating dirt from grain and noise (0 to 1). |
| Limit spot size | off | Ignore spots larger than Largest spot. |
| Largest spot (px) | 25 | Largest spot diameter repaired when Limit spot size is on (1 to 256). |
| Shot changes | Guard | Frames from another shot are never used for repair. Off: no extra care. Guard: repair frames next to a shot change more cautiously. Skip: leave frames next to a shot change unrepaired. |
| Shot-change guard | 0.75 | How cautious Guard is next to a shot change (0 to 1). |
| Flash guard | off | Leave frames detected as single-frame flashes unrepaired. |
| Extended-range input | off | Analyse values below 0 or above 1 (scene-referred material) instead of the normal display range. Cineon log turns this on automatically. |

Changing any cleaning control or the input encoding starts the analysis of the
shot again, and **Auto recovery (AI)** calculates a new matte for the new settings.

## Recovery

Automatic repair sometimes removes things that belong to the picture: a
fast-moving hand, a spark, a highlight. There are three ways to protect or put
back real picture detail:

- **Detail guard (high frequency)** (in **Cleaning**): instant, automatic
  high-frequency check against the neighbouring frames. No pre-calculation and
  no matte files; works live during playback. Leave off on stain-damaged colour
  negative.
- **Auto recovery (AI)** (in **Auto recovery (AI)**): a trained neural network
  inspects every repaired spot and saves an editable matte for the shot, with a
  **Confidence** slider and optional **Dirt check**. Slower than Detail guard,
  and can be used instead of or alongside it.
- **Manual Paint / Mask input**: paint directly in the viewer (Resolve) or
  connect a mask to give the original back (**Recovery**) or repair only
  painted spots (**Spanish dirt removal**).

In Resolve, **Method** is in the **Paint** group and the AI controls are in
**Auto recovery (AI)**. Other hosts keep them together in **Auto recovery (AI)**:

| Control | Default | What it does |
| --- | --- | --- |
| Method (Mode in other hosts) | Recovery | How painting and the Mask input are used: **Recovery** or **Spanish dirt removal** (below). |
| Auto recovery (AI) | Off | On: give back repaired spots the trained model judges to be real picture detail. |
| Dirt check | Off | On: keep the repair on one-frame dirt (blobs, hairs, fibres, specks) that Auto recovery (AI) would otherwise give back ([below](#auto-recovery)). |
| Confidence | 0.50 | Give back only spots the AI model is at least this sure about (0.20 to 0.99). Higher gives back less. If real picture is being removed, lower it; if dirt comes back, raise it. |
| Calculate recovery | button | Calculates the auto-recovery matte for the whole shot now and turns Auto recovery (AI) on. |
| Matte folder | empty | Where calculated mattes are stored. Empty: the user's application data folder (below). |

### Painting in Resolve

In DaVinci Resolve you paint directly in the effect's viewer, on the Fusion,
Color and Edit pages. No Mask Paint node is needed. Turn on the viewer's
**Open FX Overlay**, pick the **Method** and paint. In **Recovery** the strokes
give the original back; in **Spanish dirt removal** only the painted spots are
repaired.

- **Tool:** Paint, Erase (take paint away) or Select (click a stroke to move or
  resize it). **Brush:** Round, Square or Rectangle (drag from corner to
  corner).
- **Shift-drag** in the viewer changes the size, **Option/Alt-drag** the
  softness. The plugin uses no keyboard shortcuts; the keyboard stays with
  Resolve.
- **Show strokes** outlines the strokes on the current frame and switches to
  Select. **Strokes** holds **Previous stroke** and **Next stroke**, **Delete
  stroke**, **Hold (frames)** and the rectangle size. A held stroke stays in
  place; it doesn't follow motion. On Color and Edit, Previous/Next stroke
  needs Preferences → System → General → External scripting using: **Local**.
- **Undo paint** and **Redo paint** undo stroke edits without touching Resolve's
  own undo. The history lasts until the project is closed.
- **Brush options:** Opacity, Smoothing and Tablet pressure.
- **Paint in viewer** pauses editing. While the brush is used, it replaces the
  Mask input. To use a mask connected to the Mask input instead, turn off
  **Paint in viewer** and delete the strokes.

Recovery and Spanish dirt removal each keep their own cleaning settings in the
project. Spanish starts with stronger settings (Sensitivity 1.0, Extra
sensitivity on, Analysis detail 1.0, Repair amount 1.5, Motion guard 0) and
you can change them. Switching **Method** brings back that method's settings.

**Cleaning defaults** (under Advanced cleaning) saves your own settings for
the selected method. **Load my default** loads them in another node or project;
**Use factory settings** goes back to the defaults above. Nothing is loaded
automatically.

### A processed export and its original

To paint a clip that was already cleaned elsewhere back to the original, put
the processed export and the original in line, at the same size and frame rate.
Connect the original to the effect's **Additional source** input, choose
**Source setup → Paint source: Additional source** and leave Input encoding on
Video. Painting in Recovery gives the original back. Nothing is cleaned and
auto recovery is paused; only the current frame is read.

### The recovery mask (Mask input)

In hosts without viewer painting, and in Resolve projects that don't use the
built-in brush, paint on the Mask input where the original should be kept. Painted areas show
the source; everything else shows the repair. Soft edges and partial opacity
blend between the two. The mask is the input's alpha (or its first channel if it
has no alpha), so a Mask Paint, Magic Mask, roto shape or plain alpha all work.

### Auto recovery

**Auto recovery** uses a trained model that looks at every spot the
effect repaired and estimates the probability that it is real picture detail. Spots at or above **Confidence** are
given back. It gets a lot right, but only up to a point: some real detail stays
repaired and some dirt comes back. Check the matte and paint over the mistakes.
The model's weights are under CC BY-NC 4.0, not the MIT licence of the code
([WEIGHTS_LICENSE](../WEIGHTS_LICENSE)).

- **Calculate recovery** works through the whole shot and saves one probability
  map per frame. In DaVinci Resolve the calculation runs straight away with a
  progress panel (about 0.2 s per 2K frame on an NVIDIA RTX 4500 Ada or ~0.5 s
  on an Apple M5 Pro). Without the button, any frame that has no map yet is
  calculated when it renders.
- While it runs, **Calculation** shows the progress and the button becomes
  **Cancel calculation**, which stops a queued or running calculation
  immediately (including when **Bypass** is on or the node is cached). If
  Resolve has not started a full render yet, the status says so. Maps that are
  already saved are reused. A small panel also shows the progress, with its own
  **Cancel** (on Linux it is the desktop's zenity progress dialog; without
  zenity only **Calculation** shows the progress).
- Saved mattes are reused automatically while the shot and cleaning settings
  stay the same. Changing **Confidence** updates the result immediately without
  recalculating.
- Default matte folders:
  - macOS: `~/Library/Application Support/FabioColor/AdvancedDirtRemoval/Recovery`
  - Windows: `%LOCALAPPDATA%\FabioColor\AdvancedDirtRemoval\Recovery`
  - Linux: `$XDG_DATA_HOME/fabiocolor/advanced-dirt-removal/recovery` (or
    `~/.local/share/...`)

  Each shot is saved in its own folder. Delete old folders anytime to free
  space; they are recalculated when needed.

**Editing the matte.** In Resolve, Paint gives the original back and Erase
keeps the repair where the model gave back too much. With the Mask input, set
to Recovery, the mask edits the matte: unpainted areas follow the matte,
**white** strokes give the original back, **black** strokes keep the repair (take
back something the model gave back). Use **View: Auto recovery matte** to see the
matte.

**Dirt check.** With **Dirt check** on (next to Auto recovery), two checks
keep the repair on dirt that auto recovery would give back:

- **Neighbour test.** Real picture that the cleaning took away is almost always
  something that moved, so it is still in the previous or the next frame, a
  little way off. Dirt that lasts one frame is in neither. For every sizeable
  spot auto recovery would give back, the check looks for what the spot holds
  in both neighbouring frames, around the frames' overall movement. When
  neither has it, the spot keeps its repair. This catches large blobs, hairs
  and fibres. Water spray, rain and sparks are in neither frame either. The
  test leaves a spot to auto recovery when the picture around it changes from
  frame to frame, or when several such spots are close together. Most spray
  is caught that way, but not all of it: on shots with spray or rain, check
  the **Auto recovery matte** view, or turn **Dirt check** off.
- **Dirt detection model.** A second model, which recognises dirt, looks at
  the picture auto recovery produced, together with the neighbouring frames,
  and keeps the repair on up to six small spots per frame that it recognises.
  It needs a build that includes the dirt detection model.

The matte is then calculated for the whole shot at once (the first render, or
**Calculate recovery**), and again when **Confidence** changes, because the model
looks at the picture restored at that confidence. Use the **Auto recovery
matte** view to see the result.

### Spanish dirt removal

Manual frame-by-frame dust cleaning, applied only where you paint or mask. Go through
the shot frame by frame; where you see a speck you
want gone, paint a small mask over it on that frame. Only the painted spot is
repaired, from the neighbouring frames; everything else, and every frame you
don't paint, keeps the original. With the built-in brush, frames without strokes aren't cleaned at all, so
painting is fast. Spanish dirt removal does not use auto recovery. In Resolve,
auto recovery pauses while Spanish is selected and returns when you switch back
to Recovery; in other hosts, turn Auto recovery off first. With nothing painted,
Spanish dirt removal leaves the picture untouched.

**Dirt brushes in Resolve.** In **Paint**, use **Spanish dirt removal** with
**Clean this clip**. Open **Dirt brushes** and click **Find dirt (frame)**
on the frame you want to check. It analyses that frame and its neighbours on
your machine with the dirt detection model (in builds that include it) and the
neighbour test described under **Dirt check**, which finds spots that appear in
neither neighbouring frame, such as large blobs and hairs. Each spot becomes an
ordinary rectangle paint stroke on that frame. **Show strokes** and **Next stroke**
let you review, resize, disable or delete them. **Undo paint** reverses the
addition in one step. The project saves the brushes with the rest of the node.

**Find dirt (shot)** checks every frame of the clip the same way
and adds all the brushes at once (with **Repeated frames** on, each film frame
is checked once and its brushes cover all its copies). Resolve's controls wait
while it works; a progress panel shows how far it has got, and its **Cancel**
stops the check without adding any brushes.

Use **High frequency** while you paint or review dirt brushes. It makes fine
detail and residual dirt easier to see. Switch to **Restored** to check the
cleaned image and before exporting.

## Views

**View** sits next to **Input encoding** and controls what the effect renders,
including on the Deliver page in DaVinci Resolve.

**Set View to Restored before exporting the cleaned picture.** If you leave a
difference view or the recovery matte selected, that view is written into the
exported file. Switch back to **Restored** and render again if you exported one
of those views by mistake.

| View | Shows |
| --- | --- |
| Restored | the cleaned picture (default) |
| Red difference | the original picture in grey, with repairs marked in red |
| True difference | the absolute change, multiplied by **Difference gain** |
| Auto recovery matte | white where auto recovery gives the original back |
| High frequency | fine detail of the restored picture: 0.5 + (picture − Gaussian blur) × **High frequency gain**, per channel, on the picture's code values (no LUT). Flat areas are 0.5 grey; leftover specks, scratches, stains and soft or smeared repairs stand out. Display only: it never changes cleaning or recovery. |

**View options:**

| Control | Default | What it does |
| --- | --- | --- |
| Difference threshold (%) | 0.1 | Changes smaller than this are ignored. 0.1% shows only real repairs; 0 shows every tiny rounding difference. |
| Red difference intensity | 8 | Brightness of the red highlights. |
| Red highlight opacity | 0.85 | Opacity of the red highlights. |
| Grayscale background | 1 | Brightness of the grey picture behind the highlights (0 = black). |
| Difference gain | 4 | Gain of the True difference view. |
| High frequency sigma (px) | 6 | Size of the Gaussian blur the High frequency view subtracts, in full-resolution pixels (0.5 to 50). Smaller shows only the finest detail (grain, dust); larger also shows stains and soft smears. In a reduced-resolution preview or proxy render the blur is scaled to the preview's size, so the view keeps the same meaning. |
| High frequency gain | 4 | Amplification of the detail around mid grey (0 to 20). |

The High frequency view has one definition: this view and the `adr`
command-line tool (`adr clean --view high_frequency`, and `adr high-frequency`
for frames cleaned with other tools) use the same formula and the same controls
(Fabiocolor High frequency view spec v1), so a frame looks the same in both.
The plugin and the command-line tool call the same engine function. See
[CLI.md](CLI.md#high-frequency-view).

## Diagnostics, speed and limits

- **Same result everywhere.** Every GPU backend (Metal, CUDA, OpenCL) and the CPU
  fallback give identical output, so a render on one machine matches a render
  on another. Auto-recovery maps are identical between hosts too.
- **Speed.** On an Apple M5 Pro (Metal) or an NVIDIA RTX 4500 Ada (CUDA), 2K
  scans play back at real-time 24 fps in DaVinci Resolve (including Cineon log
  and Auto recovery on, via zero-copy GPU host transport and GPU-side
  finishing). Untouched Spanish dirt removal frames pass through on the GPU in
  about 1 ms. The CPU fallback works without a GPU but is much slower.
- **Backend.** The effect tries Metal, CUDA, OpenCL, then the CPU, and uses the
  first that works. CUDA needs an NVIDIA GPU with compute capability 7.5
  (Turing) or newer; older NVIDIA GPUs, such as the Quadro P5000, use OpenCL
  automatically. Set `ADR_BACKEND=metal|cuda|opencl|cpu` (optionally
  `opencl:1` for a device) to force one.
- **Log.** The effect keeps a diagnostic log (backend, device, timing, errors):
  `~/Library/Logs/FabioColor/AdvancedDirtRemoval` (macOS),
  `%LOCALAPPDATA%\FabioColor\AdvancedDirtRemoval\Logs` (Windows),
  `~/.local/state/fabiocolor/advanced-dirt-removal/logs` (Linux). Attach it to
  issue reports. `ADR_LOG=off` turns it off.
- **Review moving shots.** Very fast motion can look like dirt. Raise Motion
  guard, use auto recovery, and paint back what is left.
- **Memory and caching.** To keep painting, scrubbing and stacked nodes
  responsive, each node keeps a small bounded cache of recent cleaned frames in
  RAM, and painting nodes also share a larger cache (automatically capped at up
  to 20% of system memory). Mid-shot jumps warm up from a small local window;
  sequential renders from the start of a shot keep full motion history. Set
  `ADR_FRAME_CACHE_MB` to override the shared cache cap, or `0` to turn it off.
- **Spanish works frame by frame.** Each painted frame is cleaned once and
  keeps its repair while its own picture is unchanged, so changes on other
  frames don't affect it.
- **Auto recovery mattes** are reused while the shot and cleaning settings stay
  the same. If you change an upstream grade or effect before ADR, point **Matte
  folder** to a fresh folder before clicking **Calculate recovery**.
- **Interlaced material** is not supported; deinterlace first.

## Host notes

- **DaVinci Resolve, Fusion page:** tested with Resolve Studio 21 on macOS,
  Windows and Linux. Fusion shows all controls on one page; it does not use
  the effect's pages. A mask made at another resolution covers the same
  picture (Fusion is resolution-independent).
- **DaVinci Resolve, Color and Edit pages:** viewer painting tested with
  Resolve Studio 21 on macOS, Windows and Linux. Resolve 21.1 turns off the
  Enhanced Viewer on the Edit page; paint in its standard viewer.
- **Nuke:** tested with Nuke 17 on macOS, Windows and Linux. The mask is read at the same pixel position as the source
  (Nuke's usual behaviour); a mask with a smaller data window is zero outside it.
- **Other OFX hosts:** not tested; please report results.
- **Adobe Premiere Pro and After Effects** do not load OFX plugins. An adapter
  is planned.

## Upgrading from 1.x

Version 1.x was a Fusion macro for DaVinci Resolve that wrapped Resolve's
built-in dirt removal. Version 2.0 is a stand-alone effect with its own repair
engine, for OFX hosts. Everything the macro did is built in now: the encoding
choice, the recovery brush, Spanish dirt removal and the red difference view. The optical-flow motion mask of 1.x is replaced by **Motion
guard** and auto recovery. On macOS and Linux, installing 2.0 leaves a 1.x
macro in place; on Windows the installer replaces the 1.x installation
([INSTALL.md](INSTALL.md)).
