#pragma once

// The name lookups are in Assets/Registry/TypeNames.h; this header only forwards to it. CsvTableImporter.cpp includes it
// by this path, and that file is a source of the DataTable builder (Assets/BuilderVersions.inl): any change of its text,
// an include line too, asks for a new version of the builder. It goes with the builder's next version.
#include "Assets/Registry/TypeNames.h"
