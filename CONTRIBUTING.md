# Contributing to Studio Mixer

Thanks for wanting to help. Studio Mixer is made by one volunteer for a church's Sunday stream and shared in case it helps yours. Help is best effort, on Windows 10 and 11 (x64) with the OBS versions named in the README. macOS and Linux aren't supported.

## Questions and ideas

Ask in [Discussions](https://github.com/flyhighbarney/studio-mixer/discussions). Use [Issues](https://github.com/flyhighbarney/studio-mixer/issues) for bugs and for concrete feature requests.

## Reporting a bug

Use the bug report form. The two things that help most:
- the OBS version and the Studio Mixer version (the setup's file name);
- the OBS log: **Help → Log Files → Upload Current Log File** in OBS, then paste the link.

## Changing the code

- Open an issue first for anything bigger than a small fix, so we can agree on it before you spend the time.
- Build with CMake (`cmake --preset windows-x64`, then `cmake --build --preset windows-x64`) and run `tests\run-tests.ps1` with OBS closed before you send a change that touches audio or the desk.
- Keep a change to one thing, and say in the pull request what you tried it on.
- By sending a pull request you agree that your change is shared under this repo's licence (see `LICENSE`).

## What's out of scope

Features for one church's own setup, and anything that copies code, presets or designs from commercial software.

Everyone taking part follows the [Code of Conduct](CODE_OF_CONDUCT.md).
