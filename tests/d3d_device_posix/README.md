# d3d_device_posix

`RECOMP_D3D_DEVICE`: the runtime answers XDK D3D's GPU wait through the
title's device pointer, both ways: the fence mirror (no executor) and the
executor's semaphore releases (`RECOMP_PB_EXEC`), including a device built
after start and a semaphore field moved by a reset. Addresses are made up.

```
python3 tools/conformance/mkxbe.py
cmake -S tests/d3d_device_posix -B build/d3d-device
cmake --build build/d3d-device
./build/d3d-device/d3d_device_posix_test tools/conformance/test.xbe
```
