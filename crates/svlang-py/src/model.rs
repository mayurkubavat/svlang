//! Read-only IEEE 1800 OOP class and package semantic model wrappers for `pysvlang`.
//!
//! Exposes [`Design`], [`Package`], [`Class`], [`Property`], [`Method`], and
//! [`MethodArgument`], together with the canonicalization helpers
//! [`format_type`] and [`format_scoped_call`].

use std::sync::Arc;

use pyo3::prelude::*;
use svlang::semantic::model::{self, Direction, TypeShape, Visibility};

use crate::diagnostics::Location;
use crate::prep::{loc_from_ir, span_from_ir, SourceSpan};

/// Converts an OOP member [`Visibility`] into its lowercase string label.
fn visibility_str(v: Visibility) -> &'static str {
    match v {
        Visibility::Public => "public",
        Visibility::Protected => "protected",
        Visibility::Local => "local",
    }
}

/// Converts a method argument [`Direction`] into its SystemVerilog keyword.
fn direction_str(d: Direction) -> &'static str {
    match d {
        Direction::In => "input",
        Direction::Out => "output",
        Direction::InOut => "inout",
        Direction::Ref => "ref",
    }
}

/// Converts a [`TypeShape`] into its snake_case string label.
fn shape_str(s: TypeShape) -> &'static str {
    match s {
        TypeShape::Other => "other",
        TypeShape::DynamicArray => "dynamic_array",
        TypeShape::Queue => "queue",
        TypeShape::AssociativeArray => "associative_array",
        TypeShape::FixedUnpackedArray => "fixed_unpacked_array",
        TypeShape::UnpackedStruct => "unpacked_struct",
    }
}

/// Canonicalizes a SystemVerilog data type spelling (for example, collapsing aliases like `bit[0:0]` -> `bit`).
#[pyfunction]
pub fn format_type(ty: &str) -> String {
    svlang::format_type(ty)
}

/// Canonicalizes a scoped call expression (for example `pkg::cls::get(...)` -> `cls::get`).
#[pyfunction]
pub fn format_scoped_call(call: &str) -> String {
    svlang::format_scoped_call(call)
}

/// A SystemVerilog package definition from the semantic design model.
#[pyclass(frozen, get_all, module = "pysvlang")]
#[derive(Clone)]
pub struct Package {
    /// Declared package name.
    pub name: String,
    /// Package import clauses written inside this package.
    pub imports: Vec<String>,
    /// Typedef names declared directly in this package.
    pub typedefs: Vec<String>,
    /// Source location of the package declaration.
    pub location: Location,
    /// Source span covering the full package declaration.
    pub span: SourceSpan,
}

#[pymethods]
impl Package {
    /// Returns a debugging representation of the package.
    fn __repr__(&self) -> String {
        format!("Package({:?}, typedefs={})", self.name, self.typedefs.len())
    }
}

/// A class data property in the semantic design model.
#[pyclass(frozen, get_all, module = "pysvlang")]
#[derive(Clone)]
pub struct Property {
    /// Declared property name.
    pub name: String,
    /// Property data type as written in source.
    pub ty: String,
    /// Resolved class name when the property's type is a known class, or `None`.
    pub type_class: Option<String>,
    /// Member visibility: `"public"`, `"protected"`, or `"local"`.
    pub visibility: &'static str,
    /// True when declared `static`.
    pub is_static: bool,
    /// True when declared `const`.
    pub is_const: bool,
    /// True when declared `rand` or `randc`.
    pub is_rand: bool,
    /// True when the property holds a `virtual` interface handle.
    pub is_virtual_interface: bool,
    /// Source location of the property declaration.
    pub location: Location,
}

#[pymethods]
impl Property {
    /// Returns a debugging representation of the class property.
    fn __repr__(&self) -> String {
        format!("Property({:?}: {})", self.name, self.ty)
    }
}

/// A formal argument of a class method.
#[pyclass(frozen, get_all, module = "pysvlang")]
#[derive(Clone)]
pub struct MethodArgument {
    /// Formal argument identifier.
    pub name: String,
    /// Argument type as written in source.
    pub ty: String,
    /// Canonicalized argument type spelling.
    pub canonical_type: String,
    /// Resolved class name when the argument type is a known class, or `None`.
    pub type_class: Option<String>,
    /// Port direction: `"input"`, `"output"`, `"inout"`, or `"ref"`.
    pub direction: &'static str,
    /// Container shape (`"other"`, `"dynamic_array"`, `"queue"`, `"associative_array"`,
    /// `"fixed_unpacked_array"`, or `"unpacked_struct"`).
    pub shape: &'static str,
    /// Source location of the formal argument declaration.
    pub location: Location,
}

#[pymethods]
impl MethodArgument {
    /// Returns a debugging representation of the method argument.
    fn __repr__(&self) -> String {
        format!("MethodArgument({} {} {})", self.direction, self.ty, self.name)
    }
}

/// A function or task declared on a SystemVerilog class.
#[pyclass(frozen, get_all, module = "pysvlang")]
#[derive(Clone)]
pub struct Method {
    /// Method name.
    pub name: String,
    /// Member visibility: `"public"`, `"protected"`, or `"local"`.
    pub visibility: &'static str,
    /// True for a `task`; false for a `function`.
    pub is_task: bool,
    /// True when declared `virtual`.
    pub is_virtual: bool,
    /// True when declared `pure virtual`.
    pub is_pure: bool,
    /// True when declared `static`.
    pub is_static: bool,
    /// True when declared `extern`.
    pub is_extern: bool,
    /// True for built-in methods synthesized by the model.
    pub is_builtin: bool,
    /// Return type spelling (empty for tasks or void functions).
    pub return_type: String,
    /// True when the method returns `void` (or is a task).
    pub returns_void: bool,
    /// True when a constructor body explicitly invokes `super.new(...)`.
    pub calls_super_new: bool,
    /// Ordered formal arguments of the method.
    pub arguments: Vec<MethodArgument>,
    /// Source location of the method declaration.
    pub location: Location,
    /// Source span covering the method declaration and body.
    pub span: SourceSpan,
}

#[pymethods]
impl Method {
    /// Returns a debugging representation of the class method.
    fn __repr__(&self) -> String {
        let kind = if self.is_task { "task" } else { "function" };
        format!("Method({kind} {:?})", self.name)
    }
}

/// A SystemVerilog class or `interface class` in the semantic design model.
#[pyclass(frozen, get_all, module = "pysvlang")]
#[derive(Clone)]
pub struct Class {
    /// Unqualified class name.
    pub name: String,
    /// Enclosing package or scope name (empty when declared at root scope).
    pub scope: String,
    /// Raw `extends` base class name as written in source (empty when none).
    pub base_name: String,
    /// Resolved base class name when found in the design, or `None`.
    pub base: Option<String>,
    /// Additional `extends` base names for `interface class` multiple inheritance.
    pub extra_base_names: Vec<String>,
    /// Resolved `interface class` names listed in this class's `implements` clause.
    pub implements: Vec<String>,
    /// Package import clauses written inside this class.
    pub imports: Vec<String>,
    /// Resolved inheritance chain from this class up through its base classes.
    pub lineage: Vec<String>,
    /// True when declared `virtual class`.
    pub is_virtual: bool,
    /// True when the class declares type or value parameters.
    pub is_parameterized: bool,
    /// True when defined in a library compilation unit.
    pub is_library: bool,
    /// True when declared as an `interface class`.
    pub is_interface: bool,
    /// Source location of the class declaration.
    pub location: Location,
    /// Source span covering the full class declaration.
    pub span: SourceSpan,
    /// Data properties declared directly on this class.
    pub properties: Vec<Property>,
    /// Functions and tasks declared directly on this class.
    pub methods: Vec<Method>,
    /// Constraint block names declared on this class.
    pub constraints: Vec<String>,
    /// Typedef names declared inside this class.
    pub typedefs: Vec<String>,
}

#[pymethods]
impl Class {
    /// Returns a debugging representation of the class.
    fn __repr__(&self) -> String {
        let kind = if self.is_interface { "interface class" } else { "class" };
        format!("Class({kind} {:?}, methods={})", self.name, self.methods.len())
    }
}

/// The owned IEEE 1800 OOP class and package semantic model for a [`crate::compilation::Compilation`].
#[pyclass(frozen, module = "pysvlang")]
pub struct Design {
    /// Shared semantic design model.
    inner: Arc<svlang::Design>,
}

impl Design {
    /// Wraps an owned [`svlang::Design`] in a Python [`Design`] handle.
    pub fn from_inner(design: svlang::Design) -> Self {
        Self { inner: Arc::new(design) }
    }

    /// Resolves a `ClassId` into its class name, or `""` if out of bounds.
    fn class_name(&self, id: model::ClassId) -> String {
        self.inner.classes().get(id as usize).map(|c| c.name.clone()).unwrap_or_default()
    }

    /// Converts a semantic [`model::Class`] into a Python [`Class`] object.
    fn wrap_class(&self, c: &model::Class) -> Class {
        let files = self.inner.files();
        Class {
            name: c.name.clone(),
            scope: c.scope.clone(),
            base_name: c.base_name.clone(),
            base: c.base.map(|id| self.class_name(id)),
            extra_base_names: c.extra_base_names.clone(),
            implements: c.implements.iter().map(|&id| self.class_name(id)).collect(),
            imports: c.imports.clone(),
            lineage: c.lineage.iter().map(|&id| self.class_name(id)).collect(),
            is_virtual: c.is_virtual,
            is_parameterized: c.is_parameterized,
            is_library: c.is_library,
            is_interface: c.is_interface,
            location: loc_from_ir(files, c.loc),
            span: span_from_ir(files, &c.span),
            properties: c
                .properties
                .iter()
                .map(|p| Property {
                    name: p.name.clone(),
                    ty: p.ty.clone(),
                    type_class: p.type_class.map(|id| self.class_name(id)),
                    visibility: visibility_str(p.visibility),
                    is_static: p.is_static,
                    is_const: p.is_const,
                    is_rand: p.is_rand,
                    is_virtual_interface: p.is_virtual_interface,
                    location: loc_from_ir(files, p.loc),
                })
                .collect(),
            methods: c
                .methods
                .iter()
                .map(|m| Method {
                    name: m.name.clone(),
                    visibility: visibility_str(m.visibility),
                    is_task: m.is_task,
                    is_virtual: m.is_virtual,
                    is_pure: m.is_pure,
                    is_static: m.is_static,
                    is_extern: m.is_extern,
                    is_builtin: m.is_builtin,
                    return_type: m.return_type.clone(),
                    returns_void: m.returns_void,
                    calls_super_new: m.calls_super_new,
                    arguments: m
                        .arguments
                        .iter()
                        .map(|a| MethodArgument {
                            name: a.name.clone(),
                            ty: a.ty.clone(),
                            canonical_type: a.canonical_type.clone(),
                            type_class: a.type_class.map(|id| self.class_name(id)),
                            direction: direction_str(a.direction),
                            shape: shape_str(a.shape),
                            location: loc_from_ir(files, a.loc),
                        })
                        .collect(),
                    location: loc_from_ir(files, m.loc),
                    span: span_from_ir(files, &m.span),
                })
                .collect(),
            constraints: c.constraints.iter().map(|con| con.name.clone()).collect(),
            typedefs: c.typedefs.iter().map(|td| td.name.clone()).collect(),
        }
    }

    /// Converts a semantic [`model::Package`] into a Python [`Package`] object.
    fn wrap_package(&self, p: &model::Package) -> Package {
        let files = self.inner.files();
        Package {
            name: p.name.clone(),
            imports: p.imports.clone(),
            typedefs: p.typedefs.iter().map(|td| td.name.clone()).collect(),
            location: loc_from_ir(files, p.loc),
            span: span_from_ir(files, &p.span),
        }
    }
}

#[pymethods]
impl Design {
    /// Files indexed by locations and spans in this design model (index 0 is `""`).
    #[getter]
    fn files(&self) -> Vec<String> {
        self.inner.files().to_vec()
    }

    /// Every class and `interface class` definition in this design.
    #[getter]
    fn classes(&self) -> Vec<Class> {
        self.inner.classes().iter().map(|c| self.wrap_class(c)).collect()
    }

    /// Every package definition in this design.
    #[getter]
    fn packages(&self) -> Vec<Package> {
        self.inner.packages().iter().map(|p| self.wrap_package(p)).collect()
    }

    /// Returns the [`Class`] with `name` (unqualified or `scope::name`), or `None`.
    fn find_class(&self, name: &str) -> Option<Class> {
        self.inner.find_class(name).map(|c| self.wrap_class(c))
    }

    /// Returns the [`Package`] with `name`, or `None`.
    fn find_package(&self, name: &str) -> Option<Package> {
        self.inner.find_package(name).map(|p| self.wrap_package(p))
    }

    /// All transitive base and `interface class` ancestors of `name`, in BFS order.
    fn all_ancestors(&self, name: &str) -> Vec<String> {
        self.inner
            .find_class(name)
            .map(|c| self.inner.all_ancestors(c.id).into_iter().map(|id| self.class_name(id)).collect())
            .unwrap_or_default()
    }

    /// Every `interface class` implemented directly or transitively by `name`.
    fn implemented_interfaces(&self, name: &str) -> Vec<String> {
        self.inner
            .find_class(name)
            .map(|c| self.inner.implemented_interfaces(c.id).into_iter().map(|id| self.class_name(id)).collect())
            .unwrap_or_default()
    }

    /// True when `class_name` derives from `base_name` (or matches it).
    fn derives_from(&self, class_name: &str, base_name: &str) -> bool {
        self.inner.find_class(class_name).is_some_and(|c| self.inner.derives_from(c.id, base_name))
    }

    /// True when `class_name` implements `interface_name` (directly or through ancestors).
    fn conforms_to_interface(&self, class_name: &str, interface_name: &str) -> bool {
        let (Some(cls), Some(iface)) = (self.inner.find_class(class_name), self.inner.find_class(interface_name))
        else {
            return false;
        };
        self.inner.conforms_to_interface(cls.id, iface.id)
    }

    /// Returns a debugging representation of the semantic design model.
    fn __repr__(&self) -> String {
        format!("Design(classes={}, packages={})", self.inner.classes().len(), self.inner.packages().len())
    }
}
