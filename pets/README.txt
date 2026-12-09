CRITTERS - PETS
===============

A pet is a folder with two files:

    my_pet\
        pet.ini      what the pet is and where its animations are
        sheet.png    the sprite sheet (transparent background)

Drop the folder into your pets folder (Plugins > Critters > Open my pets
folder), restart Notepad++, and the pet appears in the menu as "Pet: <name>".

THE SPRITE SHEET
----------------
A grid of equal cells. Each ROW is one animation, frames go left to right.
Draw the pet standing on the bottom edge of its cell. Pixel art works best:
it is scaled by whole numbers, so it always stays crisp.

PET.INI
-------
    name     = Puppy            ; shown in the menu
    frame    = 16x16            ; size of one cell, in pixels
    faces    = right            ; which way the drawing looks: right or left
    lines    = 2.0              ; height on screen, in lines of text
    speed    = 7                ; walking speed, in lines of text per second
    baseline = 0                ; empty pixels under the feet, if any
    effect   = knock            ; what it does to your code (see below)

    idle     = row 0, frames 6, fps 6
    walk     = row 3, frames 4, fps 10
    run      = row 3, frames 4, fps 14      ; optional, used when far away
    jump     = row 2, frames 2, start 4     ; optional, hopping between lines
    sit      = row 2, frames 4, fps 5       ; optional, after idling a while
    sleep    = row 1, frames 2, start 2, fps 1.5    ; optional, when bored
    action   = row 4, frames 4, fps 8       ; optional, plays during the effect

Only "idle" or "walk" is required. "start" is the first column of the
animation (default 0), so several animations can share one row.

EFFECTS
-------
    knock    flicks the letter in front of it off the line
    bark     blows two letters away with a "!"
    eat      swallows a letter and spits it back a few seconds later
    none     just keeps you company

Whatever a pet does is only painted over the editor: your file is never
changed, and every letter comes back.

SHARING
-------
Zip the folder and send it. If you publish a pet, say who drew the sprites
and under which licence. The pets shipped with the plugin are all CC0
(public domain); see CREDITS.txt.
