# CTR NF VR step 10a: your driver's own arms, hands and fingers follow the controllers

Goal (the player, 2026-12-02): seated in a kart, the chosen character's own arms and hands follow
the Quest controllers, and its fingers react to the buttons: trigger = index finger, the face
buttons = thumb, grip = the other fingers. **No hand models of our own** (unlike the PS1 VR mod):
the character's own skinned arms are posed on top of its animation. First step towards steering
with the controllers and throwing items by gesture.

## How (USA 1.21)

The driver entity's model (entity `+0xb0`, a `CSkinnedModelInstance`, vtable `0x254c468`) keeps
its animation combiner at `+0x48`: an `igExternalAnimationCombiner` (vtable `0x277ffd8`), into
which Havok behaviour animation writes the pose. Its slot `+0xc0` (`0x135b340` jumps to
`0x135b350`; nothing calls it directly) turns the pose into the model's matrices:

| Field | What |
| --- | --- |
| `[c+0x18]` | the `igSkeleton2`: bones `[[s+0x18]+0x20]`, count `[[s+0x18]+0xc]`; each `igSkeletonBone`: `_name +0x10`, `_parentIndex +0x18`, `_blendMatrixIndex +0x1c`; inverse bind matrices `[s+0x28]`, one per bone with a blend index, in order |
| `[c+0x50]` | input: each bone's matrix relative to its parent (the animation's pose) |
| `[c+0x28]` | output, model space: `M[i] = L[i] * M[parent]` |
| `[c+0x38]` | output, skinning: `S[blend] = inverseBind * M[i]` |

4x4 floats, rows, row vectors. The bolt points read `[c+0x28]` (`0xa2bb70`) and multiply by the
model's world matrix (`0xb3b740`: `[model+0x20]` vtable `+0x288`, else the `igModelInstance`
`[model+0x28] +0x30`), so the head eye of the seat camera and the hand-held item follow too.

`src/runtime_vr_hands.c` puts its own function in that slot. It lets the game make its matrices;
then, only for the player's driver (the model the seat camera follows), it changes the local
matrices of `Bone_L/R_UpperArm`, `Forearm`, `Hand` and the finger bones, runs the game's function
again (so children, skinning and bolt points follow) and puts the animation's locals back. Body,
head, legs and the game's own helper bones stay the animation's.

- **Arms**: the controller's grip pose (OpenXR: `-z` through the curled fingers, `+x` right, `-y`
  wrist to knuckles) is put in the driver's model space through the same frame the head views use
  (the seat camera's eye point and axes, `world_scale`). The wrist goes where the character's own
  fist sits around the controller (from its knuckle bones), a two-bone reach turns the upper arm
  and forearm (elbow bent the way the animation bends it; out of reach = arm straight towards the
  controller), the hand turns like the controller.
- **Fingers**: from the bind pose (open hand), bent towards the palm: index by the trigger (0.25
  when resting on it), thumb when touching or pressing A/B (X/Y), the stick or the thumb rest,
  the rest by the grip. Fingers are found by name under the hand (`Thumb`, `Index`, else the one
  nearest the thumb; `Pinky`/farthest for the hand's width), so 3-finger characters work too.
- Only in the seat camera with the controllers tracked; it eases in and out over 0.2 s, otherwise
  the game's arms.

## Settings (`vr\vr.ini`, debug menu HANDS page, live)

| Key | Default | Meaning |
| --- | --- | --- |
| `hands_arms` | 1 | Arms and hands follow the controllers. |
| `hands_fingers` | 1 | Fingers follow the buttons. |
| `hand_pitch` | 0 | Degrees the hands turn up (+) / down at the wrist against the controller. |
| `hand_forward` | 0 | Game units (about cm) towards the fingertips (+) / wrist. |
| `hand_up` | 0 | Game units towards the thumb side (+) / little finger side. |

## Log (`[hands]`)

- `VR hands hook in` at start (or why it is off).
- `Controller bindings for the hands: ...` and `Controllers' grip poses tracked ...`.
- `Driver skeleton ...: Left/Right arm: ... fingers: ...` once per new skeleton (what was found).
- Every 10 s while posing: poses, how often an arm was fully stretched (controller out of reach),
  weights, trigger/grip/thumb values per hand.
