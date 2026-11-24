// The cook targets (AssetManager-Design §7.13): one row per target, an X-macro included by Assets/Targets.h, compiled into
// Release so a package can check a cooked registry's or pak's target against its own. A target is (platform, graphics
// API, flavour); its name appears in Cook.Targets, in Targets: keys, in the pak header, in Local/Cooked/<Target>/ and in
// DDC keys, so a row's Name never changes once shipped. Code holds the process-local ETarget index (invariant 12).
//
//         Enumerator      Name               Platform  Rhi       Flavour
FRT_TARGET(Win64_D3D12,    "Win64-D3D12",     "Win64",  "D3D12",  "Client")
FRT_TARGET(Win64_Headless, "Win64-Headless",  "Win64",  "None",   "Headless")
