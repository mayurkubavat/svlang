//! Pure IEEE 1800-2023 class and design model built from syntax trees.
//!
//! Every type in this module is owned and independent of the syntax trees that
//! produced it, so callers can share a [`Design`] across threads or layer
//! methodology-specific models on top of it.

use std::fmt;

/// Index of a class in [`Design::classes`]; also how classes refer to each
/// other ([`Class::base`], [`Class::lineage`], [`Property::type_class`]).
pub type ClassId = u32;

/// Access qualifier of a class member.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Visibility {
    /// No qualifier.
    Public,
    /// `protected`.
    Protected,
    /// `local`.
    Local,
}

/// Direction of a subroutine argument.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Direction {
    /// `input` (also the default when none is written).
    In,
    /// `output`.
    Out,
    /// `inout`.
    InOut,
    /// `ref` (and `const ref`).
    Ref,
}

/// Aggregate shape of a SystemVerilog data type.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum TypeShape {
    /// Anything not listed below.
    Other,
    /// `T x[]`.
    DynamicArray,
    /// `T x[$]`.
    Queue,
    /// `T x[K]` with a key type or `*`.
    AssociativeArray,
    /// `T x[N]` or `T x[A:B]`.
    FixedUnpackedArray,
    /// An unpacked `struct` (not a packed one).
    UnpackedStruct,
}

pub use sv_ir::{Loc, SourceSpan};

/// A class property (data member).
#[derive(Clone, Debug)]
pub struct Property {
    /// Declared name.
    pub name: String,
    /// Type string with parameter types resolved.
    pub ty: String,
    /// The property's type, when it is a class in this model.
    pub type_class: Option<ClassId>,
    /// Access qualifier.
    pub visibility: Visibility,
    /// Declared `static`.
    pub is_static: bool,
    /// Declared `const`.
    pub is_const: bool,
    /// Declared `rand` or `randc`.
    pub is_rand: bool,
    /// A virtual interface, or an array of them.
    pub is_virtual_interface: bool,
    /// Where the name is declared.
    pub loc: Loc,
}

/// A method (function or task) of a class, with extracted body facts.
#[derive(Clone, Debug)]
pub struct Method {
    /// Declared name (`new` for the constructor).
    pub name: String,
    /// Access qualifier.
    pub visibility: Visibility,
    /// A task rather than a function.
    pub is_task: bool,
    /// Virtual, declared so or by overriding a virtual method.
    pub is_virtual: bool,
    /// `pure virtual`.
    pub is_pure: bool,
    /// Declared `static`.
    pub is_static: bool,
    /// Has the `virtual` keyword itself (`is_virtual` also covers overrides).
    pub declared_virtual: bool,
    /// Built-in IEEE 1800 class method (`randomize`, `pre_randomize`, etc.).
    pub is_builtin: bool,
    /// Declared by a prototype in the class; `loc` is the body outside it.
    pub is_extern: bool,
    /// Return type as written; `"void"` for tasks.
    pub return_type: String,
    /// True for tasks and `void` functions.
    pub returns_void: bool,
    /// Where the method is declared (the out-of-block body for an `extern` one).
    pub loc: Loc,
    /// Byte and line/column span covering the method declaration (or out-of-block body).
    pub span: SourceSpan,
    /// Formal arguments, in order.
    pub arguments: Vec<Argument>,
    /// Declared locals only (not `this` or a function's return variable).
    pub locals: Vec<Local>,
    /// Calls in the body, in walk order (nested calls included).
    pub calls: Vec<Call>,
    /// Assignments in the body (`=`, `<=`, `+=` and the like), in walk order.
    pub assignments: Vec<Assignment>,
    /// Delays, event controls and waits in the body, in walk order.
    pub timing_controls: Vec<Loc>,
    /// `super.new(...)` is called somewhere in the body.
    pub calls_super_new: bool,
    /// Position of the `super.new(...);` statement among the top-level
    /// statements, and where it is.
    pub super_new: Option<(u32, Loc)>,
}

/// What the left side of an assignment is rooted in: `x`, `x.f`, `x[i]`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum RootKind {
    /// Anything else (a call result, a concatenation, a hierarchical name).
    Other,
    /// An argument of the method.
    Argument,
    /// A local variable of the method.
    Local,
    /// A property of the class.
    Property,
}

/// An assignment in a method body, in walk order.
#[derive(Clone, Debug)]
pub struct Assignment {
    /// Left side as written.
    pub lhs: String,
    /// Right side as written.
    pub rhs: String,
    /// `<=` rather than `=` or an operator assignment.
    pub is_non_blocking: bool,
    /// What the left side is rooted in.
    pub root_kind: RootKind,
    /// The argument, local or property assigned into.
    pub root_name: String,
    /// Where the assignment is.
    pub loc: Loc,
}

/// A call made in a method body, in the order the body is walked; calls nested
/// in arguments and in nested blocks are included.
#[derive(Clone, Debug)]
pub struct Call {
    /// As written: `"randomize"`, `"$urandom"`, `"get"`.
    pub name: String,
    /// A system task or function, or a built-in method such as `randomize()`.
    pub is_system: bool,
    /// Class (generic name) or package that declares the callee; empty if none.
    pub callee_scope: String,
    /// The callee has the `virtual` keyword itself.
    pub callee_declared_virtual: bool,
    /// The callee is built in by IEEE 1800 (`randomize` and the like).
    pub callee_builtin: bool,
    /// The first argument is the `null` literal.
    pub first_arg_is_null: bool,
    /// Where the first argument starts (line 0 when there is none).
    pub first_arg_loc: Loc,
    /// The object called on, as written (`"m_env.ap"`); empty if none.
    pub receiver: String,
    /// Written as `super.name(...)`.
    pub via_super: bool,
    /// Where the call is.
    pub loc: Loc,
}

/// A formal argument of a method.
#[derive(Clone, Debug)]
pub struct Argument {
    /// Declared name.
    pub name: String,
    /// The type as declared.
    pub ty: String,
    /// The type with typedefs resolved.
    pub canonical_type: String,
    /// The argument's type, when it is a class in this model.
    pub type_class: Option<ClassId>,
    /// Argument direction.
    pub direction: Direction,
    /// Aggregate shape of the type.
    pub shape: TypeShape,
    /// Where the argument is declared.
    pub loc: Loc,
}

/// A variable declared directly in a method's body.
#[derive(Clone, Debug)]
pub struct Local {
    /// Declared name.
    pub name: String,
    /// Resolved type string.
    pub ty: String,
    /// A virtual interface, or an array of them.
    pub is_virtual_interface: bool,
    /// Where the variable is declared.
    pub loc: Loc,
}

/// A named constraint block of a class.
#[derive(Clone, Debug)]
pub struct Constraint {
    /// Constraint block name.
    pub name: String,
    /// Where the block is declared.
    pub loc: Loc,
}

/// A use of a user macro written inside the class's text, by name without
/// the backtick.
#[derive(Clone, Debug)]
pub struct MacroUse {
    /// Macro name without the backtick.
    pub name: String,
    /// Where the macro is used.
    pub loc: Loc,
}

/// A typedef declared in the class.
#[derive(Clone, Debug)]
pub struct Typedef {
    /// Typedef name.
    pub name: String,
    /// Where the typedef is declared.
    pub loc: Loc,
}

/// A SystemVerilog package definition with source span attribution.
#[derive(Clone, Debug)]
pub struct Package {
    /// Package name.
    pub name: String,
    /// Where the package name is declared.
    pub loc: Loc,
    /// Byte and line/column span covering `package ... endpackage`.
    pub span: SourceSpan,
    /// Package-body `import` clauses (`"pkg::*"` or `"pkg::item"`), in declaration order.
    pub imports: Vec<String>,
    /// Typedefs declared directly in the package, in declaration order.
    pub typedefs: Vec<Typedef>,
}

/// A SystemVerilog class: one entry per definition. A specialization of a
/// parameterized class maps to the entry of its generic class.
#[derive(Clone, Debug)]
pub struct Class {
    /// This class's index in [`Design::classes`].
    pub id: ClassId,
    /// Class name, without parameters.
    pub name: String,
    /// Enclosing package, module or class; empty at `$unit`.
    pub scope: String,
    /// The base class as written after `extends` (generic name); empty when none.
    pub base_name: String,
    /// The base class, when it is in this model.
    pub base: Option<ClassId>,
    /// Additional `extends` base names (for `interface class` multi-inheritance).
    pub extra_base_names: Vec<String>,
    /// Additional `extends` bases resolved in this model.
    pub extra_bases: Vec<ClassId>,
    /// Interface classes named in `implements` (generic names).
    pub implements_names: Vec<String>,
    /// Interface classes in `implements` resolved in this model.
    pub implements: Vec<ClassId>,
    /// Class-body `import` clauses (`"pkg::*"` or `"pkg::item"`), in declaration order.
    pub imports: Vec<String>,
    /// Resolved inheritance chain starting with `self.id` (propagating type
    /// parameter bindings along `extends`), or empty for an unspecialized
    /// parameterized class definition.
    pub lineage: Vec<ClassId>,
    /// A `virtual class`.
    pub is_virtual: bool,
    /// A parameterized class. Members are as declared, with types read from one
    /// of its specializations, so parameter types appear resolved.
    pub is_parameterized: bool,
    /// From a library path rather than user code.
    pub is_library: bool,
    /// An `interface class`.
    pub is_interface: bool,
    /// Where the class name is declared.
    pub loc: Loc,
    /// Byte and line/column span covering `class ... endclass`.
    pub span: SourceSpan,
    /// Properties declared in this class (not inherited), in order.
    pub properties: Vec<Property>,
    /// Methods declared in this class (not inherited), in order, built-in ones
    /// included (see [`Method::is_builtin`]).
    pub methods: Vec<Method>,
    /// Named constraint blocks, in order.
    pub constraints: Vec<Constraint>,
    /// User macros used inside the class's text, in order.
    pub macros: Vec<MacroUse>,
    /// Typedefs declared in the class, in order.
    pub typedefs: Vec<Typedef>,
}

/// Wall-clock cost of a load, by stage, in milliseconds.
#[derive(Clone, Copy, Debug, Default)]
pub struct Timings {
    /// Preprocessing and parsing.
    pub parse_ms: f64,
    /// Elaboration (0 when building straight from syntax trees).
    pub elaborate_ms: f64,
    /// Building the semantic model.
    pub model_ms: f64,
    /// Copying across an external boundary (0 for native builds).
    pub copy_ms: f64,
}

/// A design that could not be loaded (bad options or unreadable sources).
/// Compile errors in SystemVerilog code are reported in [`Design::compile_errors`],
/// not as an `Error`.
#[derive(Debug)]
pub struct Error(pub String);

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(&self.0)
    }
}

impl std::error::Error for Error {}

/// Owned SystemVerilog class and file model of a compilation.
#[derive(Clone, Debug)]
pub struct Design {
    files: Vec<String>,
    classes: Vec<Class>,
    packages: Vec<Package>,
    compile_errors: u32,
    timings: Timings,
    specializations: Vec<u32>,
}

/// Alias for [`Design`], exposing the semantic class, package, and OOP query model.
pub type SemanticModel = Design;

impl Design {
    /// Constructs a [`Design`] from its owned parts.
    pub fn from_parts(files: Vec<String>, classes: Vec<Class>, compile_errors: u32, timings: Timings) -> Design {
        Design { files, classes, packages: Vec::new(), compile_errors, timings, specializations: Vec::new() }
    }

    /// Sets [`Self::packages`] on the design.
    pub fn set_packages(&mut self, packages: Vec<Package>) {
        self.packages = packages;
    }

    /// Every package in the compilation, in order.
    pub fn packages(&self) -> &[Package] {
        &self.packages
    }

    /// The first package named `name`.
    pub fn find_package(&self, name: &str) -> Option<&Package> {
        self.packages.iter().find(|p| p.name == name)
    }

    /// Sets [`Self::specializations`] for every class, by id.
    pub fn set_specializations(&mut self, counts: Vec<u32>) {
        self.specializations = counts;
    }

    /// Distinct specializations elaborated for class `id` (1 when non-generic
    /// or not tracked).
    pub fn specializations(&self, id: ClassId) -> u32 {
        self.specializations.get(id as usize).copied().unwrap_or(1)
    }

    /// Every class's [`Self::specializations`], by id (empty when unknown).
    pub fn specialization_counts(&self) -> &[u32] {
        &self.specializations
    }

    /// Consumes the design and returns `(files, classes, compile_errors, timings, specializations)`.
    pub fn into_parts(self) -> (Vec<String>, Vec<Class>, u32, Timings, Vec<u32>) {
        (self.files, self.classes, self.compile_errors, self.timings, self.specializations)
    }

    /// Consumes the design and returns `(files, classes, packages, compile_errors, timings, specializations)`.
    pub fn into_parts_with_packages(self) -> (Vec<String>, Vec<Class>, Vec<Package>, u32, Timings, Vec<u32>) {
        (self.files, self.classes, self.packages, self.compile_errors, self.timings, self.specializations)
    }

    /// Every class, indexed by [`ClassId`].
    pub fn classes(&self) -> &[Class] {
        &self.classes
    }

    /// The class with id `id`. Panics when the id is out of range.
    pub fn class(&self, id: ClassId) -> &Class {
        &self.classes[id as usize]
    }

    /// The first class named `name` (any scope).
    pub fn find_class(&self, name: &str) -> Option<&Class> {
        self.classes.iter().find(|c| c.name == name)
    }

    /// File names, indexed by [`Loc::file`]; entry 0 is the empty `"no file"`.
    pub fn files(&self) -> &[String] {
        &self.files
    }

    /// The file name of `loc`, or `""` when it has none.
    pub fn file_name(&self, loc: Loc) -> &str {
        self.files.get(loc.file as usize).map(String::as_str).unwrap_or("")
    }

    /// Parse and preprocessor error count encountered while loading.
    pub fn compile_errors(&self) -> u32 {
        self.compile_errors
    }

    /// Wall-clock cost per stage.
    pub fn timings(&self) -> Timings {
        self.timings
    }

    /// The class's base chain, nearest first, ending at the first base that is
    /// not in the model. Stops on a cycle.
    pub fn ancestors(&self, id: ClassId) -> impl Iterator<Item = &Class> {
        let mut next = self.class(id).base;
        let mut left = self.classes.len();
        std::iter::from_fn(move || {
            let cur = next.filter(|_| left > 0)?;
            left -= 1;
            let c = self.class(cur);
            next = c.base;
            Some(c)
        })
    }

    /// Direct `extends` base classes of `id` (primary `base` plus `extra_bases` for
    /// `interface class` multi-inheritance).
    pub fn direct_bases(&self, id: ClassId) -> Vec<ClassId> {
        let c = self.class(id);
        let mut out = Vec::new();
        if let Some(b) = c.base {
            out.push(b);
        }
        for &eb in &c.extra_bases {
            if !out.contains(&eb) {
                out.push(eb);
            }
        }
        out
    }

    /// All `extends` ancestors of `id` in breadth-first order (supporting multi-`extends`
    /// on `interface class` declarations without cycles).
    pub fn all_ancestors(&self, id: ClassId) -> Vec<ClassId> {
        let mut visited = vec![false; self.classes.len()];
        if (id as usize) < visited.len() {
            visited[id as usize] = true;
        }
        let mut queue = std::collections::VecDeque::from(self.direct_bases(id));
        let mut out = Vec::new();
        while let Some(cur) = queue.pop_front() {
            let idx = cur as usize;
            if idx >= visited.len() || visited[idx] {
                continue;
            }
            visited[idx] = true;
            out.push(cur);
            for next in self.direct_bases(cur) {
                if (next as usize) < visited.len() && !visited[next as usize] {
                    queue.push_back(next);
                }
            }
        }
        out
    }

    /// Transitive closure of interface classes that `id` conforms to via `implements`
    /// and inherited `extends` chains (both regular class bases and multi-`extends`
    /// interface bases), nearest first.
    pub fn implemented_interfaces(&self, id: ClassId) -> Vec<ClassId> {
        let mut visited = vec![false; self.classes.len()];
        let mut out = Vec::new();
        let mut queue = std::collections::VecDeque::new();
        let seed = |cid: ClassId, q: &mut std::collections::VecDeque<ClassId>| {
            let c = self.class(cid);
            for &imp in &c.implements {
                q.push_back(imp);
            }
            if c.is_interface {
                for b in self.direct_bases(cid) {
                    q.push_back(b);
                }
            }
        };
        seed(id, &mut queue);
        for anc in self.all_ancestors(id) {
            seed(anc, &mut queue);
        }
        while let Some(cur) = queue.pop_front() {
            let idx = cur as usize;
            if idx >= visited.len() || visited[idx] {
                continue;
            }
            visited[idx] = true;
            out.push(cur);
            for b in self.direct_bases(cur) {
                if (b as usize) < visited.len() && !visited[b as usize] {
                    queue.push_back(b);
                }
            }
        }
        out
    }

    /// True when `id` conforms to interface class `iface` (either `id == iface` for an
    /// interface class, or `iface` is reached via `implements` / `interface class extends`).
    pub fn conforms_to_interface(&self, id: ClassId, iface: ClassId) -> bool {
        let c = self.class(id);
        (c.is_interface && id == iface) || self.implemented_interfaces(id).contains(&iface)
    }

    /// True when `id` implements or extends an interface class named `name`.
    pub fn implements_name(&self, id: ClassId, name: &str) -> bool {
        let c = self.class(id);
        if c.implements_names.iter().any(|n| n == name)
            || (c.is_interface
                && (c.name == name || c.base_name == name || c.extra_base_names.iter().any(|n| n == name)))
        {
            return true;
        }
        self.all_ancestors(id).into_iter().any(|a| {
            let ac = self.class(a);
            ac.implements_names.iter().any(|n| n == name)
                || (ac.is_interface
                    && (ac.name == name || ac.base_name == name || ac.extra_base_names.iter().any(|n| n == name)))
        }) || self.implemented_interfaces(id).into_iter().any(|i| self.class(i).name == name)
    }

    /// Nearest overridden method declaration for `method_name` in `id`'s `extends`
    /// ancestors or `implements` interface conformance chain (excluding synthetic builtins).
    pub fn resolve_method_override(&self, id: ClassId, method_name: &str) -> Option<(ClassId, &Method)> {
        for anc in self.all_ancestors(id) {
            if let Some(m) = self.class(anc).methods.iter().find(|m| !m.is_builtin && m.name == method_name) {
                return Some((anc, m));
            }
        }
        for iface in self.implemented_interfaces(id) {
            if let Some(m) = self.class(iface).methods.iter().find(|m| !m.is_builtin && m.name == method_name) {
                return Some((iface, m));
            }
        }
        None
    }

    /// Full override chain for `method_name` starting at `id` (if declared on `id`),
    /// followed by overridden declarations in `all_ancestors` and `implemented_interfaces`.
    pub fn method_override_chain(&self, id: ClassId, method_name: &str) -> Vec<(ClassId, &Method)> {
        let mut out = Vec::new();
        if let Some(m) = self.class(id).methods.iter().find(|m| !m.is_builtin && m.name == method_name) {
            out.push((id, m));
        }
        for anc in self.all_ancestors(id) {
            if let Some(m) = self.class(anc).methods.iter().find(|m| !m.is_builtin && m.name == method_name) {
                out.push((anc, m));
            }
        }
        for iface in self.implemented_interfaces(id) {
            if let Some(m) = self.class(iface).methods.iter().find(|m| !m.is_builtin && m.name == method_name) {
                out.push((iface, m));
            }
        }
        out
    }

    /// Class-body `import` clauses visible in `id` (own imports plus inherited `extends`
    /// class imports, nearest first, deduplicated).
    pub fn class_imports(&self, id: ClassId) -> Vec<&str> {
        let mut out: Vec<&str> = Vec::new();
        for imp in &self.class(id).imports {
            let imp = imp.as_str();
            if !out.contains(&imp) {
                out.push(imp);
            }
        }
        for anc in self.all_ancestors(id) {
            for imp in &self.class(anc).imports {
                let imp = imp.as_str();
                if !out.contains(&imp) {
                    out.push(imp);
                }
            }
        }
        out
    }

    /// True when `id` (or an `extends` ancestor) has a class-body `import` matching
    /// `pkg_or_item` (either `"pkg::*"`, `"pkg::sym"`, or package name `"pkg"`).
    pub fn has_class_import(&self, id: ClassId, pkg_or_item: &str) -> bool {
        self.class_imports(id).into_iter().any(|imp| {
            imp == pkg_or_item
                || (!pkg_or_item.contains("::") && imp.split("::").next() == Some(pkg_or_item))
                || (imp.ends_with("::*")
                    && pkg_or_item.split_once("::").is_some_and(|(p, _)| imp.strip_suffix("::*") == Some(p)))
        })
    }

    /// True when the class is `name` or derives from it (including multi-`extends` on
    /// `interface class` declarations).
    pub fn derives_from(&self, id: ClassId, name: &str) -> bool {
        let c = self.class(id);
        c.name == name
            || c.base_name == name
            || c.extra_base_names.iter().any(|b| b == name)
            || self.all_ancestors(id).into_iter().any(|aid| {
                let a = self.class(aid);
                a.name == name || a.base_name == name || a.extra_base_names.iter().any(|b| b == name)
            })
    }

    /// Formats a SystemVerilog type or specialization string canonically, matching
    /// `sv::sema` canonical formatting semantics.
    pub fn format_type(&self, ty: &str) -> String {
        format_type(ty)
    }

    /// Formats a scoped call chain (e.g. `seq::type_id::get()`, `uvm_config_db#(int)::get(...)`)
    /// canonically, matching `sv::sema` canonical formatting semantics.
    pub fn format_scoped_call(&self, call: &str) -> String {
        format_scoped_call(call)
    }
}

/// Formats a SystemVerilog `DataType` or parameterized class specialization string
/// canonically (matching C++ `sv::sema` / slang canonical formatting semantics).
///
/// Examples:
/// - `"uvm_config_db #( int )"` -> `"uvm_config_db#(int)"`
/// - `"uvm_config_db #( string )"` -> `"uvm_config_db#(string)"`
/// - `"uvm_config_db #( bit [0:0] )"` -> `"uvm_config_db#(bit)"`
/// - `"reg [7:0]"` -> `"logic[7:0]"`
/// - `"virtual interface bus_if #( 8 )"` -> `"virtual bus_if#(8)"`
pub fn format_type(ty: &str) -> String {
    let trimmed = ty.trim();
    if trimmed.is_empty() {
        return String::new();
    }
    let compact = compact_type_tokens(trimmed);
    let normalized = normalize_type_head(&compact);
    normalize_param_lists(&normalized)
}

/// Formats a scoped-chain call expression or reference canonically, stripping any
/// trailing call argument list `( ... )` and normalizing each scope/specialization segment.
///
/// Examples:
/// - `"seq :: type_id :: get()"` -> `"seq::type_id::get"`
/// - `"uvm_config_db #( int ) :: get(this, \"\", \"k\", v)"` -> `"uvm_config_db#(int)::get"`
pub fn format_scoped_call(call: &str) -> String {
    let trimmed = strip_trailing_call_parens(call.trim());
    if trimmed.is_empty() {
        return String::new();
    }
    let parts = split_top_level_scope(trimmed);
    let formatted: Vec<String> = parts.into_iter().map(format_type).filter(|s| !s.is_empty()).collect();
    formatted.join("::")
}

/// Joins scope/method segments with `"::"`, formatting each segment canonically.
pub fn format_scoped_chain(segments: &[&str]) -> String {
    segments.iter().map(|s| format_type(s)).filter(|s| !s.is_empty()).collect::<Vec<_>>().join("::")
}

fn compact_type_tokens(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    let chars: Vec<char> = s.chars().collect();
    let mut i = 0;
    let is_word = |c: char| c.is_ascii_alphanumeric() || c == '_' || c == '$';
    let mut in_string = false;
    while i < chars.len() {
        let ch = chars[i];
        if in_string {
            out.push(ch);
            if ch == '\\' && i + 1 < chars.len() {
                i += 1;
                out.push(chars[i]);
            } else if ch == '"' {
                in_string = false;
            }
            i += 1;
            continue;
        }
        if ch == '"' {
            in_string = true;
            out.push(ch);
            i += 1;
            continue;
        }
        if ch.is_ascii_whitespace() {
            while i < chars.len() && chars[i].is_ascii_whitespace() {
                i += 1;
            }
            if i >= chars.len() || out.is_empty() {
                continue;
            }
            let prev = out.chars().last().unwrap_or(' ');
            let next = chars[i];
            if is_word(prev) && is_word(next) {
                out.push(' ');
            }
            continue;
        }
        if ch == ':' && i + 1 < chars.len() && chars[i + 1] == ':' {
            while out.ends_with(' ') {
                out.pop();
            }
            out.push_str("::");
            i += 2;
            while i < chars.len() && chars[i].is_ascii_whitespace() {
                i += 1;
            }
            continue;
        }
        if matches!(ch, '#' | '(' | ')' | '[' | ']' | ',') {
            while out.ends_with(' ') {
                out.pop();
            }
            out.push(ch);
            i += 1;
            while i < chars.len() && chars[i].is_ascii_whitespace() {
                i += 1;
            }
            continue;
        }
        out.push(ch);
        i += 1;
    }
    out
}

fn normalize_type_head(s: &str) -> String {
    let s =
        if let Some(rest) = s.strip_prefix("virtual interface ") { format!("virtual {rest}") } else { s.to_string() };
    let s = if let Some(rest) = s.strip_prefix("reg") {
        if rest.is_empty() || rest.starts_with([' ', '[', '$']) {
            format!("logic{rest}")
        } else {
            s
        }
    } else {
        s
    };
    let s = match s.as_str() {
        "realtime" => "real".to_string(),
        "int signed" => "int".to_string(),
        "integer signed" => "integer".to_string(),
        "byte signed" => "byte".to_string(),
        "shortint signed" => "shortint".to_string(),
        "longint signed" => "longint".to_string(),
        "bit unsigned" | "bit[0:0]" | "bit unsigned[0:0]" => "bit".to_string(),
        "logic unsigned" | "logic[0:0]" | "logic unsigned[0:0]" => "logic".to_string(),
        "time unsigned" => "time".to_string(),
        "bit signed[0:0]" => "bit signed".to_string(),
        "logic signed[0:0]" => "logic signed".to_string(),
        _ => s,
    };
    s
}

fn normalize_param_lists(s: &str) -> String {
    let bytes = s.as_bytes();
    let mut out = String::with_capacity(s.len());
    let mut i = 0;
    while i < bytes.len() {
        if bytes[i] == b'#' && i + 1 < bytes.len() && bytes[i + 1] == b'(' {
            let mut depth = 0usize;
            let mut in_str = false;
            let start = i + 2;
            let mut end = start;
            let mut j = i + 1;
            while j < bytes.len() {
                match bytes[j] {
                    b'\\' if in_str && j + 1 < bytes.len() => j += 1,
                    b'"' => in_str = !in_str,
                    b'(' if !in_str => depth += 1,
                    b')' if !in_str => {
                        depth -= 1;
                        if depth == 0 {
                            end = j;
                            break;
                        }
                    }
                    _ => {}
                }
                j += 1;
            }
            if depth == 0 && end >= start {
                let inner = &s[start..end];
                let args = split_top_level_commas(inner)
                    .into_iter()
                    .map(|a| {
                        if let Some((name, val)) = split_named_param_arg(a) {
                            format!(".{}({})", name.trim(), format_type(val))
                        } else {
                            format_type(a)
                        }
                    })
                    .collect::<Vec<_>>()
                    .join(",");
                out.push_str("#(");
                out.push_str(&args);
                out.push(')');
                i = end + 1;
                continue;
            }
        }
        let ch = s[i..].chars().next().unwrap();
        out.push(ch);
        i += ch.len_utf8();
    }
    out
}

fn split_named_param_arg(arg: &str) -> Option<(&str, &str)> {
    let trimmed = arg.trim();
    let rest = trimmed.strip_prefix('.')?;
    let open = rest.find('(')?;
    let close = rest.rfind(')')?;
    if close <= open {
        return None;
    }
    let name = rest[..open].trim();
    if name.is_empty() || !name.bytes().all(|b| b.is_ascii_alphanumeric() || b == b'_') {
        return None;
    }
    Some((name, &rest[open + 1..close]))
}

fn split_top_level_commas(s: &str) -> Vec<&str> {
    let mut out = Vec::new();
    let bytes = s.as_bytes();
    let mut depth_paren = 0usize;
    let mut depth_brack = 0usize;
    let mut depth_brace = 0usize;
    let mut in_str = false;
    let mut start = 0;
    let mut i = 0;
    while i < bytes.len() {
        match bytes[i] {
            b'\\' if in_str && i + 1 < bytes.len() => i += 1,
            b'"' => in_str = !in_str,
            b'(' if !in_str => depth_paren += 1,
            b')' if !in_str => depth_paren = depth_paren.saturating_sub(1),
            b'[' if !in_str => depth_brack += 1,
            b']' if !in_str => depth_brack = depth_brack.saturating_sub(1),
            b'{' if !in_str => depth_brace += 1,
            b'}' if !in_str => depth_brace = depth_brace.saturating_sub(1),
            b',' if !in_str && depth_paren == 0 && depth_brack == 0 && depth_brace == 0 => {
                out.push(s[start..i].trim());
                start = i + 1;
            }
            _ => {}
        }
        i += 1;
    }
    out.push(s[start..].trim());
    out
}

fn split_top_level_scope(s: &str) -> Vec<&str> {
    let mut out = Vec::new();
    let bytes = s.as_bytes();
    let mut depth_paren = 0usize;
    let mut depth_brack = 0usize;
    let mut depth_brace = 0usize;
    let mut in_str = false;
    let mut start = 0;
    let mut i = 0;
    while i < bytes.len() {
        match bytes[i] {
            b'\\' if in_str && i + 1 < bytes.len() => i += 1,
            b'"' => in_str = !in_str,
            b'(' if !in_str => depth_paren += 1,
            b')' if !in_str => depth_paren = depth_paren.saturating_sub(1),
            b'[' if !in_str => depth_brack += 1,
            b']' if !in_str => depth_brack = depth_brack.saturating_sub(1),
            b'{' if !in_str => depth_brace += 1,
            b'}' if !in_str => depth_brace = depth_brace.saturating_sub(1),
            b':' if !in_str
                && depth_paren == 0
                && depth_brack == 0
                && depth_brace == 0
                && i + 1 < bytes.len()
                && bytes[i + 1] == b':' =>
            {
                out.push(s[start..i].trim());
                start = i + 2;
                i += 2;
                continue;
            }
            _ => {}
        }
        i += 1;
    }
    out.push(s[start..].trim());
    out
}

fn strip_trailing_call_parens(s: &str) -> &str {
    let s = s.trim();
    if !s.ends_with(')') {
        return s;
    }
    let bytes = s.as_bytes();
    let mut depth = 0usize;
    let mut in_str = false;
    let mut open_idx = None;
    let mut i = 0;
    while i < bytes.len() {
        match bytes[i] {
            b'\\' if in_str && i + 1 < bytes.len() => i += 1,
            b'"' => in_str = !in_str,
            b'(' if !in_str => {
                if depth == 0 {
                    open_idx = Some(i);
                }
                depth += 1;
            }
            b')' if !in_str => {
                depth = depth.saturating_sub(1);
                if depth == 0 && i == bytes.len() - 1 {
                    if let Some(open) = open_idx {
                        let before = s[..open].trim_end();
                        if !before.ends_with('#') {
                            return before;
                        }
                    }
                }
            }
            _ => {}
        }
        i += 1;
    }
    s
}
