# Place your patched `libPPCS_API.so` here

This repository does **not** ship the vendor library. Supply your own:

1. Extract `lib/armeabi-v7a/libPPCS_API.so` from your LookCam APK.
2. Patch it:  `python3 ../scripts/patch-lib.py libPPCS_API.so libPPCS_API.so`
   (or output straight into this folder).
3. The result must be `libs/libPPCS_API.so`.

`*.so` in this folder is git-ignored.
