# Critters

**Your code has bugs. Now you can see them.**

A Notepad++ plugin that lets small animals loose on your code. A spider crawls over it, a cat knocks letters off the lines, ants carry your words away, and a pack of pixel pets follows your mouse.

![Critters](docs/poster.png)

![Critters in action](demo.gif)

The 20 second promo video is attached to the [latest release](../../releases/latest).

## It is harmless

Critters only paints on top of the editor. It never changes your file, never moves your caret, and every letter goes back to its place. Press **Esc** and they all go to sleep.

## Install

1. Download the x64 zip from the [latest release](../../releases/latest).
2. Close Notepad++.
3. Unzip it into a new folder `plugins\Critters` inside the Notepad++ folder, so you get `plugins\Critters\Critters.dll`.
4. Start Notepad++ and open **Plugins > Critters**.

Needs the 64-bit Notepad++.

## Who lives there

| Critter | What it does |
| --- | --- |
| Spider | Made of letters, walks on your text and infects it |
| Spider 3D | A sprite spider that crawls along your lines |
| Cat | Sits on a line and knocks letters off |
| Ants | Steal your words, one letter at a time |
| Sparks | Your typing lights up, with a combo counter |
| Pets | Puppies, cats, a fox, a wolf, a bear, a rabbit and more |

There is also a built-in recorder: **Plugins > Critters > Record a 10 second GIF** saves a clip you can share.

## Make your own pet

A pet is a folder with a sprite sheet and a small text file. Draw one, drop it in, and it shows up in the menu. The format is in [pets/README.txt](pets/README.txt).

Made a good one? Open a pull request and it can ship with the plugin.

## Build

Visual Studio 2022 Build Tools, then run `build.bat`. The result is `build\Critters.dll`.

## Credits

Code under the MIT licence (see [LICENSE](LICENSE)). The bundled pet sprites are public domain (CC0) from OpenGameArt. The artists are listed in [pets/CREDITS.txt](pets/CREDITS.txt).
