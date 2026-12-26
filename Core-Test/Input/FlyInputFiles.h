#pragma once

// The fly camera's input files, in both forms: version 1's line formats as a project holds them, each with the GUID of its
// meta, and the documents `migrate documents` makes of them, byte for byte. Shared by the migration's test, which turns the
// one into the other, and the evaluator's, which flies a camera with both.

#include "Containers/String.h"


namespace frt::test::flyinput
{
struct SFlyInputFile
{
	FStringLiteral Name;        // below Content/Input, without an extension
	FStringLiteral Extension;   // version 1's
	FStringLiteral Guid;
	FStringLiteral Text;
	FStringLiteral Document;
};


inline constexpr SFlyInputFile Actions[] = {
	{
		"IA_EnableMove", ".frtinputaction", "a78fae121a544458b39998b4a0757a74",
		"version: 1\n# FRT input action\n\naction: IA_EnableMove\ntype: Button\n",
		"$type: frt.InputAction\n$version: 2\nKind: Button\n"
	},
	{
		"IA_MoveForward", ".frtinputaction", "69260ebe9b61454a892f65cea0e6bcc5",
		"version: 1\n# FRT input action\n\naction: IA_MoveForward\ntype: Button\n",
		"$type: frt.InputAction\n$version: 2\nKind: Button\n"
	},
	// The file says another name than its own: the runtime went by the file's.
	{
		"IA_MoveLeft", ".frtinputaction", "bb4b3f9a10b54232a35144116fd6dada",
		"version: 1\n# FRT input action\n\naction: IA_MoveRight\ntype: Button\n",
		"$type: frt.InputAction\n$version: 2\nKind: Button\n"
	},
	{
		"IA_MoveUp", ".frtinputaction", "6b90b39f9594436b942c9b1ec6f34456",
		"version: 1\n# FRT input action\n\naction: IA_MoveUp\ntype: Button\n",
		"$type: frt.InputAction\n$version: 2\nKind: Button\n"
	},
};

inline constexpr SFlyInputFile Map = {
	"IAM_Editor", ".frtinputmap", "7e8d9bb3b8b7450b958b27b53d5f659c",
	"version: 1\n# FRT input actions\n\n"
	"action: IA_EnableMove\ntype: Button\nbind: MouseButton Right\n\n"
	"action: IA_MoveForward\ntype: Axis\nbind: Key W scale=1\nbind: Key S scale=-1\n\n"
	"action: IA_MoveLeft\ntype: Axis\nbind: Key A scale=1\nbind: Key D scale=-1\n\n"
	"action: IA_MoveUp\ntype: Axis\nbind: Key Space scale=1\nbind: Key LeftCtrl scale=-1\nbind: Key RightCtrl scale=-1\n",
	"$type: frt.InputActionMap\n$version: 2\nActions:\n"
	"  IA_EnableMove:\n"
	"    Action: { $asset: a78fae121a544458b39998b4a0757a74, path: /Project/Input/IA_EnableMove.frt }\n"
	"    Bindings:\n"
	"      - MouseButton Right\n"
	"  IA_MoveForward:\n"
	"    Action: { $asset: 69260ebe9b61454a892f65cea0e6bcc5, path: /Project/Input/IA_MoveForward.frt }\n"
	"    KindOverride: Axis\n"
	"    Bindings:\n"
	"      - Key W scale=1\n"
	"      - Key S scale=-1\n"
	"  IA_MoveLeft:\n"
	"    Action: { $asset: bb4b3f9a10b54232a35144116fd6dada, path: /Project/Input/IA_MoveLeft.frt }\n"
	"    KindOverride: Axis\n"
	"    Bindings:\n"
	"      - Key A scale=1\n"
	"      - Key D scale=-1\n"
	"  IA_MoveUp:\n"
	"    Action: { $asset: 6b90b39f9594436b942c9b1ec6f34456, path: /Project/Input/IA_MoveUp.frt }\n"
	"    KindOverride: Axis\n"
	"    Bindings:\n"
	"      - Key Space scale=1\n"
	"      - Key LeftCtrl scale=-1\n"
	"      - Key RightCtrl scale=-1\n",
};
}
