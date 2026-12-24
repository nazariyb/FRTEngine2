$type: frt.InputActionMap
$version: 2
Actions:
  IA_EnableMove:
    Action: { $asset: a78fae121a544458b39998b4a0757a74, path: /Project/Input/IA_EnableMove.frt }
    Bindings:
      - MouseButton Right
  IA_MoveForward:
    Action: { $asset: 69260ebe9b61454a892f65cea0e6bcc5, path: /Project/Input/IA_MoveForward.frt }
    KindOverride: Axis
    Bindings:
      - Key W scale=1
      - Key S scale=-1
  IA_MoveLeft:
    Action: { $asset: bb4b3f9a10b54232a35144116fd6dada, path: /Project/Input/IA_MoveLeft.frt }
    KindOverride: Axis
    Bindings:
      - Key A scale=1
      - Key D scale=-1
  IA_MoveUp:
    Action: { $asset: 6b90b39f9594436b942c9b1ec6f34456, path: /Project/Input/IA_MoveUp.frt }
    KindOverride: Axis
    Bindings:
      - Key Space scale=1
      - Key LeftCtrl scale=-1
      - Key RightCtrl scale=-1
