//! Read-only IEEE 1800 OOP class/package [`Design`] wrappers and type formatters for `pysvlang`.

use std::sync::Arc;

use pyo3::prelude::*;
use svlang::semantic::model::{self, Direction, TypeShape, Visibility};

use crate::prep::{loc_from_ir, span_from_ir, SourceSpan};
use crate::Location;

fn visibility_str(v: Visibility) -> &'static str {
    match v {
        Visibility::Public => "public",
        Visibility::Protected => "protected",
        Visibility::Local => "local",
    }
}

fn direction_str(d: Direction) -> &'static str {
    match d {
        Direction::In => "input",
        Direction::Out => "output",
        Direction::InOut => "inout",
        Direction::Ref => "ref",
    }
}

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
    pub name: String,
    pub imports: Vec<String>,
    pub typedefs: Vec<String>,
    pub location: Location,
    pub span: SourceSpan,
}

#[pymethods]
impl Package {
    fn __repr__(&self) -> String {
        format!("Package({:?}, typedefs={})", self.name, self.typedefs.len())
    }
}

/// A class data property in the semantic design model.
#[pyclass(frozen, get_all, module = "pysvlang")]
#[derive(Clone)]
pub struct Property {
    pub name: String,
    pub ty: String,
    pub type_class: Option<String>,
    pub visibility: &'static str,
    pub is_static: bool,
    pub is_const: bool,
    pub is_rand: bool,
    pub is_virtual_interface: bool,
    pub location: Location,
}

#[pymethods]
impl Property {
    fn __repr__(&self) -> String {
        format!("Property({:?}: {})", self.name, self.ty)
    }
}

/// A formal argument of a class method.
#[pyclass(frozen, get_all, module = "pysvlang")]
#[derive(Clone)]
pub struct MethodArgument {
    pub name: String,
    pub ty: String,
    pub canonical_type: String,
    pub type_class: Option<String>,
    pub direction: &'static str,
    pub shape: &'static str,
    pub location: Location,
}

#[pymethods]
impl MethodArgument {
    fn __repr__(&self) -> String {
        format!("MethodArgument({} {} {})", self.direction, self.ty, self.name)
    }
}

/// A function or task declared on a SystemVerilog class.
#[pyclass(frozen, get_all, module = "pysvlang")]
#[derive(Clone)]
pub struct Method {
    pub name: String,
    pub visibility: &'static str,
    pub is_task: bool,
    pub is_virtual: bool,
    pub is_pure: bool,
    pub is_static: bool,
    pub is_extern: bool,
    pub is_builtin: bool,
    pub return_type: String,
    pub returns_void: bool,
    pub calls_super_new: bool,
    pub arguments: Vec<MethodArgument>,
    pub location: Location,
    pub span: SourceSpan,
}

#[pymethods]
impl Method {
    fn __repr__(&self) -> String {
        let kind = if self.is_task { "task" } else { "function" };
        format!("Method({kind} {:?})", self.name)
    }
}

/// A SystemVerilog class or `interface class` in the semantic design model.
#[pyclass(frozen, get_all, module = "pysvlang")]
#[derive(Clone)]
pub struct Class {
    pub name: String,
    pub scope: String,
    pub base_name: String,
    pub base: Option<String>,
    pub extra_base_names: Vec<String>,
    pub implements: Vec<String>,
    pub imports: Vec<String>,
    pub lineage: Vec<String>,
    pub is_virtual: bool,
    pub is_parameterized: bool,
    pub is_library: bool,
    pub is_interface: bool,
    pub location: Location,
    pub span: SourceSpan,
    pub properties: Vec<Property>,
    pub methods: Vec<Method>,
    pub constraints: Vec<String>,
    pub typedefs: Vec<String>,
}

#[pymethods]
impl Class {
    fn __repr__(&self) -> String {
        let kind = if self.is_interface { "interface class" } else { "class" };
        format!("Class({kind} {:?}, methods={})", self.name, self.methods.len())
    }
}

/// The owned IEEE 1800 OOP class and package semantic model for a [`Compilation`].
#[pyclass(frozen, module = "pysvlang")]
pub struct Design {
    inner: Arc<svlang::Design>,
}

impl Design {
    pub fn from_inner(design: svlang::Design) -> Self {
        Self { inner: Arc::new(design) }
    }

    fn class_name(&self, id: model::ClassId) -> String {
        self.inner.classes().get(id as usize).map(|c| c.name.clone()).unwrap_or_default()
    }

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

    fn __repr__(&self) -> String {
        format!("Design(classes={}, packages={})", self.inner.classes().len(), self.inner.packages().len())
    }
}
