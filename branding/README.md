# nane visual identity

Write the product name as **nane**. Its expanded form is **not an engine**. Use lowercase in prose and window titles. The SDK uses `nane::` in C++ and `NANE_` for configuration definitions.

## Windows desktop tools

![Desktop icon family](desktop-tools.png)

Launcher uses a folded blue N, Editor an amber cube, Character Studio a violet portrait and Vegetation Studio a green leaf. They share a graphite tile. Windows shortcuts and SDL window titles use resource group 1 of each executable.

Run **build_desktop_icons.ps1** under Windows PowerShell to regenerate all nine sizes (16 to 256 px) in **icons/**. Copy the project manager ICO to the launcher as **resources/nane-launcher.ico**. Copy the studio ICOs to their respective **resources/** folders under their original names. The editor builds directly from **icons/**. The engine embeds these same files for SDK consumers.

## Original identity

The folded lowercase **n** remains the engine mark. Mint identifies its face and tangerine marks the cut end.

![Original nane icon family](nane-icon-sheet.png)

## Colors

![Six nane palette swatches with sRGB values](palette.png)

| Color | sRGB | Proposed use |
| --- | --- | --- |
| Midnight | `#142129` | Main canvas and icon tile |
| Slate | `#293A43` | Raised panels and secondary surfaces |
| Paper | `#EAF4F0` | Main text on dark surfaces |
| Mist | `#A9BDBB` | Secondary text and inactive labels |
| Mint | `#70E1BF` | Focus and selected controls |
| Tangerine | `#FF966B` | Attention and the small cut edge on the mark |

Use Midnight text on filled Mint or Tangerine controls. The exact values are in [palette.json](palette.json).

## Artwork

[Application mark](nane-mark.png) · [Icon family](nane-icon-sheet.png) · [Windows icons](icons/)

The original two source PNGs carry the ImageGen prompts in their Description metadata. Each ICO contains 16, 20, 24, 32, 40, 48, 64, 128 and 256 px images. New game projects use the cube icon by default.
