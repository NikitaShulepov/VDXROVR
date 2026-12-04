VDXROVR VDXR Mirror - Native OBS Studio Plugin (Windows x64)
==================================================================

This plugin adds a unified source:
  "VDXR Mirror (Video + Game Audio)"

Features:
- Captures 16:9 OpenXR eye projection (Left / Right / Side-by-Side) at 720p or 1080p
- Optional temporal smoothing, rotational stabilization, and VR overlays
- Isolated VR game process audio via Windows WASAPI Process Loopback (no Discord/system sounds)

Installation:
1. Automatic (MSI Installer): The MSI installer automatically installs the plugin into:
     %ProgramData%\obs-studio\plugins\VDXROVR-OBS-Mirror\
   Simply restart OBS Studio and add "VDXR Mirror (Video + Game Audio)" to your scene.
2. From App: Open VDXROVR -> Settings -> VR -> VDXR Mirror (OBS)
   and click "Install / Open OBS Plugin" to install or repair it in %ProgramData%.
3. Manual (Standard OBS Studio 28-33+): Copy this entire "obs-plugin" folder contents into:
     C:\ProgramData\obs-studio\plugins\VDXROVR-OBS-Mirror\
   so that the DLL path is:
     C:\ProgramData\obs-studio\plugins\VDXROVR-OBS-Mirror\bin\64bit\VDXROVR-OBS-Mirror.dll
   (Note: Do NOT install into %APPDATA%\obs-studio\plugins\ - OBS Studio on Windows only scans %ProgramData%\obs-studio\plugins\.)
4. Portable OBS Studio: Copy VDXROVR-OBS-Mirror.dll into:
     <OBS-Portable>\obs-plugins\64bit\VDXROVR-OBS-Mirror.dll
