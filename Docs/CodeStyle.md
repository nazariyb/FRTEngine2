# Code style

How the engine's C++ is laid out and named, and how that is enforced. The layout is clang-format's (`.clang-format`) plus
a few rules of `Tools/Lint/Style.py`; the names follow the rules below, which `Style.py` checks with tree-sitter. Third-party
code (`ThirdParty/`), generated files (`*.generated.h`, `*.generated.inl`) and the templates frozen at an older game module
ABI (`Core-Test/FrozenTemplates`, which are there to stay as they were) are never laid out nor checked.

Every file has this layout since one mass reformat. The code written before these rules does not have the names yet: until
one rename pass (see [Enforcement](#enforcement)), only the names a change introduces are checked. Write new code in this
style even beside legacy names such as `SFoo`, `CBar` or `EBaz`.

## Layout

clang-format 19.1.5 with `.clang-format`, and what Style.py adds. It is the layout of the Rider profile the engine was begun
with; where that says nothing, an option has the value the code followed most when this was written.

**Lay a file out with `FRT.bat style --fix <file>`, not with an editor's Format Document.** Visual Studio 2022 ships the same
clang-format and knows none of the rules Style.py adds: it fills or breaks the rows of tables and enums, and no later run can
tell what they were. Rider formats with a clang-format of its own, a newer one.

- tabs for indentation, 4 columns wide, blanks for what is aligned within a line; lines up to 120 columns. A comment and a
  string literal stay as their author wrote them: a `//` comment behind code may pass column 120, and the code before it is
  laid out as if it were not there;
- braces on their own line (Allman) for namespaces, types, functions, control statements, `case` blocks, lambdas and
  `extern "C"`; empty bodies stay together (`{}`); braces always, even around one statement. `case` and `default` stand one
  tab in from their `switch`. A function of one statement inside its class (below the line of its `template <...>` too), a
  lambda of one and a `case` of one or two stand on one line where they fit
  (`uint32 Count () const { return Dense.Count(); }`, `case 2: Run(); break;`), but not a function whose statement holds a
  lambda;
- a space between a declared function's name and its parentheses, an operator's too, before a lambda's and a reference to an
  array's: `void Run (int X);`, `bool operator== (const Id& Rhs) const;`, `[&] (int Y) { ... }`, `float (&Out)[4]`, but none
  in a call, a macro's neither, and in the type of a function: `Run(3)`, `FRT_FIELD(X)`, `std::function<void(int)>`;
- a call or a declaration that does not fit on its line goes on below the parenthesis, one tab deeper: a call's arguments as
  many to a line as fit, the parameters of a function, a pointer to one or a lambda one to a line. clang-format takes a
  `static_assert`, a variable at namespace scope and what a constructor initializes a member with for a declaration: their
  arguments may stand one to a line as well. A condition begins beside its parenthesis; one behind a declaration
  (`if (T X = F(); X && ...)`) that does not fit there begins below the `;`. The arguments of a name so short that a break
  wins no room (`Add(`) begin beside the parenthesis too, and at times a chain of calls that is the only argument, or those
  of a call behind an `&&` or `||`;
- an operator leads the line it wraps to, one tab deeper (`&&`, `<<`, `+`, `?`, `:`), but an `=` ends its line; a lambda's
  body stands under the statement that holds it;
- a constructor's initializers stand below its head, one to a line, each behind its colon or comma, and so do two bases or
  more that do not fit beside the name of their class; a `requires` clause has a line of its own (put one of several parts
  in parentheses: behind `A<T> && (B)` clang-format takes the function for a part of it), and `template <...>` the one its
  author gave it;
- namespaces are not indented, nested ones neither; a directive stands at the beginning of its line, one within an `#if` too;
- `T* Name`, `T& Name`: the `*` and `&` beside the type; a return type stands on its function's line, but a word of five
  capitals or more typed alone above it (`HRESULT`) stays there, as it could be a macro;
- a space before a braced initializer and inside it (`Id { 1u, 2u }`); three blanks before a `//` comment behind code, and
  such comments on neighbouring lines aligned;
- `<...>` includes before `"..."` ones, by hand: nothing sorts includes, as their order can matter (`<dxcapi.h>` needs
  `<Windows.h>` before it);
- at most two blank lines in a row; a newline at the end of the file.

Style.py adds what clang-format cannot say, or lays out as no one here would:

- **exactly two blank lines** around a namespace and around a class, struct or union definition in a namespace or a class,
  its comment counted with it. None are needed where the scope around it begins or ends, behind an access specifier
  (`public:`), and at either end of the `#if` block it stands in. A class local to a function keeps its lines as they are;
- **a blank line** at least between a function with a body or an enum of several lines and what is declared beside it;
  functions of one line may stand together, and those without a body whatever lines their parameters take;
- **`virtual` beside `override`**: an overriding member function, destructor included, says both
  (`virtual void Run () override;`);
- **a lambda in several lines** has its braces on lines of their own, as a `requires` expression has; the call, its other
  arguments and the lambda's head stay together on one line where they fit, and what follows goes on behind its `}`. In a
  braced list, and in what a constructor initializes a member with, its body stands under the element that holds it, and in
  the head of an `if` or a loop one tab further in than that, so that it is not taken for the statement's own;
  clang-format counts the body's columns from the statement, so there a line can be a little wider than 120. Within a `?`, a
  `||` or a call within a call the body of such a lambda reads badly under the statement: give the lambda a name above it;
- **a conditional expression** stands on one line where it fits on one. Else `?` and `:` both begin a line, and what is left
  of a condition that does not fit in front of them stands two tabs in. In a chain of them (`a ? b : c ? d : e`) each `:`
  leads a line, and a `?` that does not fit behind its condition stands one tab further in;
- **three operands or more of one operator** that stand one to a line (the conditions of a rule, the parts of a sum) stay so,
  but not those of a `<<`;
- **a macro's arguments** at the beginning of a line that do not fit beside its name: on one line below the parenthesis if
  they fit there, else one to a line, and always so if one of them is a macro's call or a string literal. In a reflected type
  (`FRT_FIELD`) they stand like a call's, in a class like a function's parameters;
- **a braced list that does not fit on one line** begins below its `{`, one tab deeper, and its `}` has a line of its own.
  Its elements stand on one line there if they fit, unless one of them has a name (`.X = 1`) or all of them are lists, the
  rows of a table: then each has a line. If they do not fit, each has one if any of them is a list with something in it;
  else as many stand on a line as fit, but one that needs several lines by itself;
- **no line stands further right than one tab from the line it goes on with**: what is in a bracket is measured from the line
  of the bracket, the rest of a statement or an argument from its first line, never from a column in the middle of a line.
  Only where two brackets open on one line and more of the outer one follows, what is in the inner one stands another tab in;
- **what takes several lines anyway begins behind what comes before it**: a value behind its `=` or `return` (a lambda whose
  head does not fit there, below it), an operand behind its operator, and `.View()`, `!= 0` or `/ 1000.0` behind the bracket
  that closes before it, as the message of a check (`<< "why"`) does behind the end of a lambda;
- **string literals** side by side stay so, and those below one another too: at one column if the first of them begins its
  line, one tab in if it stands behind something (`<<`, `return`, a parenthesis). An operator before the first of them leads
  its line;
- **the rows of a braced list stay** when it breaks right after its `{`, those of an enum too: a table says something by its
  rows. With several elements on a line, columns made by hand or comments behind the rows, nothing within a row moves (one
  wider than 120 columns is broken before an element, one element that needs several lines gets them); with one element to a
  line, each keeps its line and is laid out. A list with a directive (`#if`) or a `// clang-format off` in it keeps all its
  lines.

Columns made by hand anywhere else (the `=` of neighbouring lines below one another, the arguments of one call below those of
another) go. A table of that kind stands between `// clang-format off` and `// clang-format on`, where nothing is laid out.
What a macro stands for keeps the layout its author gave it, too.

Style.py also helps clang-format with comments: one that goes on below the code it stands after stays aligned with its first
line, and one on a line of its own stays with the code it is indented like (clang-format counts a tab as one column there,
and moves such comments to and fro). In a block comment whose lines all begin with a `*`, each stands below the first one's.

A new macro that is written as a statement without a semicolon, as `FRT_FIELD(X)` is, goes into `StatementMacros` in
`.clang-format`. Else two of them on one line, and what follows, are one statement to clang-format; and behind an `if` without
braces nothing says where such a statement ends, so the file is refused (`STYLE003`).

These steps run over a file until they change nothing, since clang-format changes some of its own output: what one run leaves,
the next finds right. And they change nothing but the layout: `virtual` and the braces around a statement are all they may
add, and a file whose words, signs and literals would not all be the same afterwards keeps the layout it has (`STYLE003`).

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
| `_A` | an abstract class: code or state, its own or a base's, and at least one pure virtual function | a pure virtual function; not all pure without data, on no base but an `_I` (that is `_I`) |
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

A name std or a third-party API requires and the rules above do not foresee takes `// NOLINT(naming)` beside its declaration,
or `// NOLINTNEXTLINE(naming)` above it, with the reason. If the declaration takes several lines any of them will do, and
the exemption holds for all its names (a function's parameters), but not for what its body declares.

### What Style.py reports

| Code | What |
|---|---|
| `STYLE000` | the check could not run (no Python 3.11 for the hook) |
| `STYLE001` | lines not laid out (without `--fix`) |
| `STYLE002` | lines that change on every run of the layout: the file keeps the one it has until they are written another way |
| `STYLE003` | a layout that would change what the code says: the file keeps the one it has. Most often there is a slip on the line named or above it (a parenthesis too many), or an unknown macro behind an `if` without braces; if not, Style.py is at fault |
| `STYLE004` | a file that was not checked: it is no code yet (an unresolved merge conflict, a bracket or an `#if` without an end, UTF-16 text), it has more than twelve `#if` within one another, or Style.py or clang-format stopped at it by a fault of its own, which the message names |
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

Five layers, each catching what the one before let through:

1. **The editor**, best effort, while you type: `.clang-format` and `.editorconfig`. Visual Studio 2022 (Tools > Options >
   Text Editor > C/C++ > Code Style > Formatting: enable ClangFormat support) and Rider (ClangFormat support in its C++ code
   style settings) read them, each with the clang-format it ships; whole files are for `FRT.bat style --fix <file>` (see
   [Layout](#layout)). Drop Rider's own naming rules (`C`/`S` prefixes), which these replace.
2. **Claude Code's hook** (`.claude/settings.json`): after each edit, `Style.py --claude-hook` lays out the changed lines of
   the C++ file the agent touched, with those the edit put deeper in braces or less deep, and tells it which lines moved. It
   waits while an edit has left the file half written (a bracket open until the next one), and then lays out what all of
   them changed; where it cannot read the code, or the layout would change it, it says so and leaves the file. Only in a
   checkout of the engine that has `Style.py` and in the engine's projects: a session edits older worktrees and other
   repositories too, whose style is another. It installs nothing, so before `FRT.bat setup` or a first commit brought the
   tools it does nothing.
3. **The pre-commit hook** (`Tools/GitHooks/pre-commit`, check 7), on in a clone that `FRT.bat setup` ran in since
   these rules came; in an older one `git config core.hooksPath` prints nothing until `FRT.bat setup --hooks`. It lays out
   the staged files whole, stages the result and writes it into the working files too, merged with any unstaged edits
   there, and the commit goes on ("fix and continue"). Of a merge commit it takes the files the merge itself made, out of
   both sides or in a conflict; one git commits by itself no hook can change, so CI names a file it leaves not laid out. A
   new name that breaks a rule refuses the commit, with the rule and a suggestion: only a person can choose what a name
   should mean. So does a file the tool cannot lay out (`STYLE002` to `STYLE004`). `git commit --no-verify` skips it once;
   `FRT.bat setup --hooks=off` turns it off for the clone and keeps it off until `FRT.bat setup --hooks`.
4. **The merge gate** (`FRT.bat verify`): the layout of every file, the names a branch brings (against `main`), and the
   tool's own tests (`Tools/Lint/StyleTest.py`), whether the hook is on in the clone or not.
5. **CI** (`.github/workflows/Style.yml`): the same check, check only, over the files each push or pull request changed,
   whole, and the names on the lines it changed; then the tool's own tests.

By hand:

```
FRT.bat style                    the C++ files the working tree changed, against HEAD
FRT.bat style --fix              lays them out
FRT.bat style --fix <file>...    lays out these files, changed or not
FRT.bat style --staged           what the hook would check
FRT.bat style --base=origin/main what CI checks: the commits since the merge base
FRT.bat style --whole <file>...  these files and every name in them
FRT.bat style --all              the layout of every tracked C++ file (its names too after the rename pass)
```

Many files, as with `--all`, are shared out among processes: `python -I Tools/Lint/Style.py --all --jobs=<n>` takes at most `n`
of them (half the processors by default, and never more than 16).

The tools are pinned (`clang-format==19.1.5`, `tree-sitter`, `tree-sitter-cpp`; `PINS` in Style.py): the same clang-format
everywhere is the only way two machines agree on a layout. They live in a virtual environment per user,
`%LOCALAPPDATA%\FRTEngine\StyleTools` (`~/.cache/FRTEngine/StyleTools` elsewhere; `FRT_STYLE_TOOLS_DIR` overrides it),
which `FRT.bat setup` makes, and which Style.py makes on first use otherwise: the one download the engine needs. Python 3.11
or newer runs it, as the pinned tree-sitter needs it.

**The legacy period.** One commit laid out every file (`FRT.bat style --all --fix`), and since then whole files are checked:
the first of the two switches at the top of Style.py, `bWholeFiles = True`. The names are still to come: the second,
`bLegacyNames = True`, checks a declaration on a changed line only when its name is new: one the file's old version did not
declare, and, for a type, a macro or a namespace, one no file declared before (moved code keeps its name). Separate commits
will rename the legacy names, and then it flips: from then on the hook and CI check every name of a file too.
`.git-blame-ignore-revs` lists those commits so that blame skips them. GitHub reads it by itself; Git, once this ran in the
clone's main checkout:

```
git config blame.ignoreRevsFile "$(git rev-parse --show-toplevel)/.git-blame-ignore-revs"
```

The name alone, without its folder, makes blame fail in every checkout older than that file; this way it fails only while
the main checkout is.

A project whose code was written before the reformat has it laid out file by file, as its commits touch them, or at once
with its own `FRT.bat style --all --fix`.

A branch begun before the reformat takes it in without a conflict over layout: it merges the commit before the reformat,
then the reformat itself as a layout run of its own, then the rest. `git show main:.git-blame-ignore-revs` names the
commit, `<reformat>` here. In PowerShell 7 or Git Bash:

```
git merge <reformat>~1 &&
git merge -s ours --no-commit <reformat> &&
./FRT.bat style --all --fix &&
git commit -a --no-verify -m "Take in the reformat, this branch laid out the same way" &&
git merge main
```

Each step needs the one before it (`&&`): `-s ours` takes none of the reformat's text and not that of a merge that failed
above it, and would record both as taken. After a conflict commit its merge, then go on with the next line; until the
layout run is committed, the branch would undo the reformat for every file. A conflict over a builder's GUID
(`Core/Source/Assets/BuilderVersions.inl` and the tests that quote one) takes main's side, and then each builder
`FRT.bat check-builders` names gets a new one. In the end `git diff --stat main` must list the files the branch changed
and no other.
