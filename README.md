# Akeba (starter version 0.1)

## Build
Needs CMake 3.22+, Git, and a C++ compiler (Visual Studio 2022 on Windows, Xcode on Mac).

    cmake -B build
    cmake --build build --config Release

The VST3 is in build/Akeba_artefacts/Release/VST3. Copy it to your DAW's VST3 folder if the build didn't.

## Stem splitting
Install Python, then `pip install demucs` (FFmpeg may also be needed). If Split stems can't start it, click Find Demucs.

## Use
- Load or drop a song. MIDI notes 36 to 51 play 16 equal slices; click the waveform to audition.
- Split stems, then pick vocals, drums, bass or other.
- Match vocal chain, then route your own vocal into Akeba's "Vocal In" input (depends on DAW support).

## Limits
The chain match is an estimate (two EQ shelves, compression, reverb). It can't recover the song's
actual plug-ins, presets, pitch correction or delay. Only sample music you have the rights to use.

## FL Studio
After matching, Export for FL saves a settings sheet to Documents for Fruity Parametric EQ 2, Fruity Compressor and Fruity Reeverb 2. It is a text file to dial in by hand, not an .fst preset yet.
