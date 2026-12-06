$type: frt.DataTable
$rowType: Blank.ShapeRow
$rowVersion: 2
Rows:
  Cube:
    Mesh: Cube
    Extent: [ 1, 1, 1 ]
    Subdivisions: 1
    Material: { $asset: 38b60dc10f7b44c4a521f8867f856994, path: /Project/Materials/Shape.frt }
    Translation: [ -1.5, 0.5, 0 ]
  Floor:
    Mesh: Grid
    Width: 12
    Depth: 12
    CellsWide: 16
    CellsDeep: 16
    Material: { $asset: 55f7bd0fe90549b99f3a850eed11b1b9, path: /Project/Materials/Floor.frt }
  Light:
    Mesh: Sphere
    Radius: 0.2
    Slices: 24
    Stacks: 24
    Material: { $asset: 0830f233234c412ea36211829c6e3fb1, path: /Project/Materials/Light.frt }
    Translation: [ 0, 2.5, -1 ]
  Sphere:
    Mesh: Sphere
    Radius: 0.6
    Slices: 32
    Stacks: 32
    Material: { $asset: 38b60dc10f7b44c4a521f8867f856994, path: /Project/Materials/Shape.frt }
    Translation: [ 1.5, 0.6, 0 ]
