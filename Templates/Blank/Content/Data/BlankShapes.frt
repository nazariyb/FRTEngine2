$type: frt.DataTable
$rowType: Blank.ShapeRow
Rows:
  Cube:
    Mesh: Cube
    Extent: [ 1, 1, 1 ]
    Subdivisions: 1
    Material: Shape
    Translation: [ -1.5, 0.5, 0 ]
  Floor:
    Mesh: Grid
    Width: 12
    Depth: 12
    CellsWide: 16
    CellsDeep: 16
    Material: Floor
  Light:
    Mesh: Sphere
    Radius: 0.2
    Slices: 24
    Stacks: 24
    Material: Light
    Translation: [ 0, 2.5, -1 ]
  Sphere:
    Mesh: Sphere
    Radius: 0.6
    Slices: 32
    Stacks: 32
    Material: Shape
    Translation: [ 1.5, 0.6, 0 ]
