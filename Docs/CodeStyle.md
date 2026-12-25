# Code style

How the engine's C++ is laid out and named, and how that is enforced. The layout is clang-format's (`.clang-format`) plus
a few rules of `Tools/Lint/Style.py`; the names follow the rules below, which `Style.py` checks with tree-sitter. Third-party
code (`ThirdParty/`), generated files (`*.generated.h`, `*.generated.inl`) and the templates frozen at an older game module
ABI (`Core-Test/FrozenTemplates`, which are there to stay as they were) are never laid out nor checked.

The code written before these rules has neither the layout nor the names everywhere: until one mass reformat and one
rename pass (see [Enforcement](#enforcement)), only the lines a change touches are laid out, and only the names a change
introduces are checked. Write new code in this style even beside legacy names such as `SFoo`, `CBar` or `EBaz`.

## Layout

clang-format 19.1.5 with `.clang-format`, the version Visual Studio 2022 ships, so its Format Document agrees but for the
rules Style.py adds. It is the layout of the Rider profile the engine was begun with; where that says nothing, an option has
the value the code followed most when this was written.

- tabs for indentation, 4 columns wide, blanks for what is aligned within a line; lines up to 120 columns, but a comment and
  a string literal stay as their author wrote them;
- braces on their own line (Allman) for namespaces, types, functions, control statements, `case` blocks, lambdas and
  `extern "C"`; empty bodies stay together (`{}`), and a short function inside its class or a short lambda may stand on one
  line (`uint32 Count () const { return Dense.Count(); }`); braces always, even around one statement;
- a space between a declared function's name and its parentheses, an operator's too, and before a lambda's:
  `void Run (int X);`, `bool operator== (const Id& Rhs) const;`, `[&] (int Y) { ... }`, but none in a call: `Run(3)`;
- a call or a declaration that does not fit on its line goes on below the parenthesis, one tab deeper: a call's arguments as
  many to a line as fit, a function's parameters one to a line;
- `&&`, `||`, `<<`, `?` and `:` lead the line they wrap to, one tab deeper; a lambda's body stands under the statement that
  holds it;
- a constructor's initializers stand below its head, one to a line, each behind its colon or comma; a base list that does
  not fit breaks before each comma too;
- namespaces are not indented, nested ones neither;
- `T* Name`, `T& Name`: the `*` and `&` beside the type; a return type stays on its function's line;
- a space before a braced initializer and inside it (`Id { 1u, 2u }`); three blanks before a comment behind code, and such
  comments on neighbouring lines aligned;
- `<...>` includes before `"..."` ones, by hand: nothing sorts includes, as their order can matter (`<dxcapi.h>` needs
  `<Windows.h>` before it);
- at most two blank lines in a row; a newline at the end of the file.

Style.py adds what clang-format cannot say:

- **exactly two blank lines** around a class, struct or union definition and around a namespace, its comment counted with
  it, except next to the brace that opens or closes the scope around it, an access specifier (`public:`) or an `#if`;
- **`virtual` beside `override`**: an overriding member function, destructor included, says both
  (`virtual void Run () override;`);
- **a lambda in several lines** has its braces on lines of their own; the call, its other arguments and the lambda's head stay
  together on one line where they fit. In a braced list its body stands under the element that holds it; clang-format counts
  the body's columns from the statement, so there a line can be a little wider than 120;
- **a conditional expression in several lines** has `?` and `:` both at the beginning of a line; a chain of them
  (`a ? b : c ? d : e`) only each `:`;
- **a braced list that does not fit on one line** begins below its `{`, one tab deeper, and its `}` has a line of its own.
  Lists in it and elements with a name (`.X = 1`) stand one to a line, others as many to a line as fit;
- **no line stands further right than one tab from the line it goes on with**: what is in a bracket is measured from the line
  of the bracket, the rest of a statement or an argument from its first line, never from a column in the middle of a line;
- **the rows of a braced list stay** when it was written so: a table says something by its rows. With several elements on a
  line, columns made by hand or comments behind the rows, nothing within a row moves (one wider than 120 columns is broken
  before an element); with one element to a line, each keeps its line and is laid out.

It also helps clang-format with one thing: a comment that goes on below the code it stands after stays aligned with its first
line, and a comment on a line of its own stays with the code it is indented like (clang-format counts a tab as one column
there, and moves such comments to and fro). And a new macro that is written as a statement without a semicolon, as
`FRT_FIELD(X)` is, goes into `StatementMacros` in `.clang-format`: else two of them on one line, and all that follows, are one
statement to clang-format.

These steps run over a file until they change nothing, since clang-format changes some of its own output: what one run leaves,
the next finds right. Between `// clang-format off` and `// clang-format on` nothing is laid out.

## Naming

A name says what a thing *means*; the technical kind of a type is a suffix that extends the `struct` or `class` keyword,
and a role a type plays across features is a prefix. A type and a variable never differ by case alone.

### Types

`[Family_]Name[_Kind]`, with at least one of the two markers, and each part PascalCase.

| Kind | Means | Style.py checks |
|---|---|---|
| `_T` | a type with behavior or identity | no pure virtual function (that is `_A` or `_I`) |
| `_D` | data with value semantics: a copy is an equal, independent value; getters, setters, small derived values and initializing constructors are fine | no virtual function, no user-written destructor, copies not deleted, no owning or sync member (`unique_ptr`, a mutex, `atomic`, a thread), bases only `_D` |
| `_I` | an interface | only pure virtual functions (beside a destructor and defaulted or deleted special members), no data, bases only `_I` |
| `_A` | an abstract class: code or state, and at least one pure virtual function | a pure virtual function; not all pure without data (that is `_I`) |
| `_H` | a non-owning reference to something owned elsewhere: a handle, a view, a span, a function reference, an iterator | — |
| `_E` | an enum, flag enums too (their name says `Flags`) | every enum is `_E` |
| `_C` | a concept | every concept is `_C` |

Whether a struct or a class, the keyword is free (`struct` for `_D` by convention). Families mark a role across features;
a namespace says where code lives:

| Family | Means | Kind it implies |
|---|---|---|
| `Comp_` | a component: something added to an entity to give it a property | `_D` |
| `Sys_` | a system | `_T` |

With a family the kind suffix is left off (`Comp_Health`), though writing it is not wrong (`Comp_Health_D`). A new family
goes into `FAMILIES` in `Tools/Lint/Style.py` and into this table.

- **Templates** take the same suffixes, nothing more (`Array_T`, `Box_D<TValue>`).
- **Type template parameters** are `T`, or `T` + PascalCase (`TValue`, `TArgs`); non-type ones are PascalCase (`Count`),
  `b` + PascalCase for a bool (`bConst`).
- **Aliases** take their target's kind (`using Path_D = std::filesystem::path;`). A fundamental type keeps its own
  spelling (`using uint32 = std::uint32_t;`, HLSL's `float4`).
- **Vocabulary types** are marked like any other (`String_D`, `StringView_H`, `Array_T`, `FunctionRef_H`).
- **Names std requires** of a member (`value_type`, `iterator`, `promise_type`, ...) keep them.

### Functions

PascalCase. One that returns a bool asks a question: `IsReady`, `HasRecord`, `CanWrite` (left to review). An override is
named by its base, and the names std's protocols call (`begin`, `end`, `size`, `data`, `swap`, `get`, `push_back`, the
coroutine and allocator ones) keep them.

### Variables

| What | Rule | Example |
|---|---|---|
| Parameter | PascalCase | `Path`, `Options` |
| ... that would hide a member | `In` + PascalCase (`/W4` warns otherwise) | `Matcher_T (Keys_D&& InKeys) : Keys(std::move(InKeys))` |
| ... the function writes its result to | `Out` + PascalCase | `bool TryParse (StringView_H Text, uint32& OutValue)` |
| Field | PascalCase | `FrameBudgetMs` |
| Local, structured binding, lambda held in a local | lowerCamelCase | `hash`, `onDone` |
| Constant with static storage (namespace scope, `static` member, `static` local) | `k` + PascalCase | `kMaxMounts`, `kCrcTable` |
| Mutable state with static storage, the same places | `g` + PascalCase | `gListeners` |
| Constant of a class template or a specialization (a trait), variable template | PascalCase, no `k` | `IsBitwiseCopyable<T>`, `bDefined`, std's `value` |
| A local constant (not `static`), a `const` field | as any local or field | `constexpr uint32 batchSize = 256;` |

A few lowercase letters, on variables only and never on types or functions, carry what a name alone would not:

| Letter | Says | Kind of marker |
|---|---|---|
| `g` | shared and mutable: careful | storage |
| `k` | shared and fixed: read it from anywhere | storage |
| `b` | holds yes or no (`bool`, `std::atomic<bool>`) | content |
| `h` | a raw OS handle, closed by hand | content |

Storage comes first, then content, then `In` or `Out`: `gbUnattended`, `kbDebugBuild`, `bOutFound`, `hWnd`. `b` frees a
bool from names that read as something else (`bRow`, `bMap`, `bWriter`) and keeps questions for functions
(`bool bReady; bool IsReady () const;`). A lambda that returns a bool is held under a question, without `b`: it holds a
function (`isVisible`).

### Enums

Prefer `enum class`; its values are PascalCase (`AssetFormat_E::Binary`). A plain `enum` is for what needs one (integer
indexes and bit math in hot code, an interface with C), and then

- says why on the line above: `// Unscoped: indexes RayCounts[] in a hot loop`;
- states its underlying type (`: uint32`);
- prefixes its values with the capitals of its name part and `_`: `RC_Primary`, `RC_Count` for `RayCounter_E`. Two plain
  enums in one scope with the same capitals: make one an `enum class`.

No anonymous enum for constants: `static constexpr uint32 kCount = 4;`.

### Namespaces and macros

Namespaces are lowercase (`frt::assets`, `detail`, `query_bench`). std's and a third-party library's, reopened to specialize
their templates (`std::hash`, `YAML::convert`), are theirs: nothing in them is checked.

The engine's macros are `FRT_` + ALL_CAPS (`FRT_ASSERT`). Macros a third-party header or the platform reads keep their
names (`NOMINMAX`, `WIN32_LEAN_AND_MEAN`, the `NO*` switches of windows.h, `STB*`, `IMGUI_*`, `VULKAN_HPP_*`, `CGLTF_*`,
names starting with `_`; `FOREIGN_MACROS` in Style.py lists them).

### A name something else fixes

A name std or a third-party API requires and the rules above do not foresee takes `// NOLINT(naming)` on its line, or
`// NOLINTNEXTLINE(naming)` on the line above, with the reason.

### What Style.py reports

| Code | What |
|---|---|
| `STYLE000` | the check could not run (no Python 3.11 for the hook) |
| `STYLE001` | lines not laid out (without `--fix`) |
| `STYLE002` | lines that change on every run of the layout: the file keeps the one it has until they are written another way |
| `STYLE003` | a layout that would change what the code says, a fault of Style.py: the file keeps the one it has |
| `NAME001` | a type name: no marker, an unknown family or kind, a part not PascalCase |
| `NAME002` | a kind that does not fit the type (a `_D` with a virtual function, an enum that is not `_E`, ...) |
| `NAME003` | a function name |
| `NAME004` | a parameter |
| `NAME005` | a field or a static member |
| `NAME006` | a local or a static local |
| `NAME007` | a variable at namespace scope, a variable template |
| `NAME008` | a template parameter |
| `NAME009` | an enum value, a plain enum's reason or underlying type, an anonymous enum |
| `NAME010` | a namespace |
| `NAME011` | a macro |

## Enforcement

Four layers, each catching what the one before let through:

1. **The editor**, best effort: `.clang-format` and `.editorconfig`. Visual Studio 2022 formats with its bundled
   clang-format (Tools > Options > Text Editor > C/C++ > Code Style > Formatting: enable ClangFormat support). Rider: turn
   on ClangFormat support in its C++ code style settings, and drop its own naming rules (`C`/`S` prefixes), which these
   replace.
2. **Claude Code's hook** (`.claude/settings.json`): after each edit, `Style.py --claude-hook` lays out the changed lines of
   the C++ file the agent touched and tells it which lines moved. Only in a checkout of the engine that has `Style.py` and in
   the engine's projects: a session edits older worktrees and other repositories too, whose style is another. It installs
   nothing, so before `FRT.bat setup` or a first commit brought the tools it does nothing.
3. **The pre-commit hook** (`Tools/GitHooks/pre-commit`, check 7), on in every clone `FRT.bat setup` ran in: it lays out the
   staged lines, stages the result and writes it into the working file too, merged with any unstaged edits there, and
   the commit goes on ("fix and continue"). A new name that breaks a rule refuses the commit, with the rule and a
   suggestion: only a person can choose what a name should mean. `git commit --no-verify` skips it once;
   `FRT.bat setup --hooks=off` turns it off for the clone and keeps it off until `FRT.bat setup --hooks`.
4. **CI** (`.github/workflows/Style.yml`): the same check, check only, over the lines each push or pull request changed,
   then the tool's own tests (`Tools/Lint/StyleTest.py`).

By hand:

```
FRT.bat style                    the working tree's changed C++ lines, against HEAD (untracked files whole)
FRT.bat style --fix              lays them out
FRT.bat style --staged           what the hook would check
FRT.bat style --base=origin/main what CI checks: the commits since the merge base
FRT.bat style --whole <file>...  whole files, changed or not, and every name in them
FRT.bat style --all              the layout of every tracked C++ file (its names too after the rename pass)
```

Many files, as with `--all`, are shared out among processes: `python -I Tools/Lint/Style.py --all --jobs=<n>` takes at most `n`
of them (half the processors by default).

The tools are pinned (`clang-format==19.1.5`, `tree-sitter`, `tree-sitter-cpp`; `PINS` in Style.py): the same clang-format
everywhere is the only way two machines agree on a layout. They live in a virtual environment per user,
`%LOCALAPPDATA%\FRTEngine\StyleTools` (`~/.cache/FRTEngine/StyleTools` elsewhere; `FRT_STYLE_TOOLS_DIR` overrides it),
which `FRT.bat setup` makes, and which Style.py makes on first use otherwise: the one download the engine needs. Python 3.11
or newer runs it, as the pinned tree-sitter needs it.

**The legacy period.** Two switches at the top of Style.py hold the rules back for the code written before them:
`bWholeFiles = False` lays out only the lines a change touches, so a commit never reformats code it did not change, and
`bLegacyNames = True` checks a declaration on a changed line only when its name is new: one the file's old version did
not declare, and, for a type, a macro or a namespace, one no file declared before (moved code keeps its name). Once the
branches in flight have landed, one commit lays out every file (`FRT.bat style --all --fix`), separate commits rename
the legacy names, `.git-blame-ignore-revs` lists those commits so that blame skips them, and both switches flip: from then
on the hook and CI check whole files and every name.
