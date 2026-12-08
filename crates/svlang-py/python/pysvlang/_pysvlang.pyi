# Type stubs for the native module. Keep in step with src/lib.rs.
import builtins
from os import PathLike
from typing import Mapping, Optional, Sequence, Union

__version__: str
SYNTAX_KINDS: list[str]
TOKEN_KINDS: list[str]
NET_OPS: list[str]
VALUE_KINDS: list[str]

class SvlangError(Exception): ...

class LowerError(SvlangError):
    diagnostics: list[NetlistDiagnostic]
    unsupported: bool

class Location:
    file: str
    line: int
    column: int
    expansion_file: Optional[str]
    expansion_line: Optional[int]

class SourceSpan:
    file: str
    start_line: int
    start_column: int
    end_line: int
    end_column: int
    start_offset: int
    end_offset: int
    expansion_file: Optional[str]
    expansion_line: Optional[int]
    @property
    def byte_len(self) -> int: ...

class MacroDef:
    name: str
    file: str
    line: int
    column: int
    params: Optional[list[str]]
    body: str

class MacroUse:
    name: str
    file: str
    line: int
    column: int
    end_line: Optional[int]
    end_column: Optional[int]
    function_like: bool
    defined: bool
    args: list[str]

class SkippedRange:
    file: str
    start_line: int
    start_column: int
    end_line: int
    end_column: int
    start_offset: int
    end_offset: int

class IncludeEdge:
    file: str
    line: int
    column: int
    raw_name: str
    target_file: str

def format_type(ty: str) -> str: ...
def format_scoped_call(call: str) -> str: ...

class Diagnostic:
    file: str
    line: int
    column: int
    stage: str
    severity: str
    message: str

class SyntaxError:
    message: str
    location: Optional[Location]

class Token:
    @property
    def kind(self) -> str: ...
    @property
    def text(self) -> str: ...
    @property
    def leading_trivia(self) -> str: ...
    @property
    def from_macro(self) -> bool: ...
    @property
    def index(self) -> int: ...
    @property
    def location(self) -> Optional[Location]: ...

class SyntaxNode:
    @property
    def kind(self) -> str: ...
    @property
    def id(self) -> int: ...
    @property
    def tree(self) -> SyntaxTree: ...
    @property
    def children(self) -> list[Union[SyntaxNode, Token]]: ...
    @property
    def child_nodes(self) -> list[SyntaxNode]: ...
    @property
    def tokens(self) -> list[Token]: ...
    @property
    def text(self) -> str: ...
    @property
    def bare_text(self) -> str: ...
    @property
    def location(self) -> Optional[Location]: ...
    @property
    def span(self) -> Optional[SourceSpan]: ...
    def child(self, kind: str) -> Optional[SyntaxNode]: ...
    def walk(self) -> list[SyntaxNode]: ...
    def find_all(self, kind: str) -> list[SyntaxNode]: ...

class SyntaxTree:
    @property
    def root(self) -> SyntaxNode: ...
    @property
    def files(self) -> list[str]: ...
    @property
    def errors(self) -> list[SyntaxError]: ...
    @property
    def is_library(self) -> bool: ...
    @property
    def macro_defs(self) -> list[MacroDef]: ...
    @property
    def macro_uses(self) -> list[MacroUse]: ...
    @property
    def skipped_ranges(self) -> list[SkippedRange]: ...
    @property
    def includes(self) -> list[IncludeEdge]: ...
    def preorder(self) -> list[SyntaxNode]: ...
    def tokens(self) -> list[Token]: ...
    def file_text(self, index: int = 0) -> str: ...
    def dump(self) -> str: ...
    def __len__(self) -> int: ...

class Signal:
    name: str
    width: int
    signed: bool

class NetlistDiagnostic:
    file: str
    line: int
    column: int
    message: str
    unsupported: bool

class Value:
    @property
    def id(self) -> int: ...
    @property
    def width(self) -> int: ...
    @property
    def signed(self) -> bool: ...
    @property
    def four_state(self) -> bool: ...
    @property
    def kind(self) -> str: ...
    @property
    def op(self) -> Optional[str]: ...
    def op_params(self) -> dict[str, Union[int, bool, str]]: ...
    def operands(self) -> list[Value]: ...
    @property
    def name(self) -> Optional[str]: ...
    @property
    def bits(self) -> Optional[str]: ...
    @property
    def int(self) -> Optional[builtins.int]: ...
    @property
    def register(self) -> Optional[Register]: ...
    @property
    def memory(self) -> Optional[Memory]: ...
    @property
    def location(self) -> Optional[Location]: ...
    def __eq__(self, other: object) -> bool: ...
    def __hash__(self) -> builtins.int: ...

class Register:
    @property
    def name(self) -> str: ...
    @property
    def width(self) -> int: ...
    @property
    def signed(self) -> bool: ...
    @property
    def is_latch(self) -> bool: ...
    @property
    def clock(self) -> Optional[Value]: ...
    @property
    def edge(self) -> Optional[str]: ...
    @property
    def async_reset(self) -> Optional[tuple[Value, bool, Value]]: ...
    @property
    def latch_enable(self) -> Optional[Value]: ...
    @property
    def init(self) -> Optional[str]: ...
    @property
    def next(self) -> Value: ...
    @property
    def out(self) -> Value: ...
    @property
    def location(self) -> Optional[Location]: ...
    def __eq__(self, other: object) -> bool: ...
    def __hash__(self) -> int: ...

class MemoryWrite:
    clock: Optional[Value]
    edge: Optional[str]
    addr: Value
    data: Value
    enable: Value

class Memory:
    @property
    def name(self) -> str: ...
    @property
    def width(self) -> int: ...
    @property
    def depth(self) -> int: ...
    @property
    def low_index(self) -> int: ...
    @property
    def signed(self) -> bool: ...
    def init(self) -> list[tuple[int, str]]: ...
    def writes(self) -> list[MemoryWrite]: ...
    def __eq__(self, other: object) -> bool: ...
    def __hash__(self) -> int: ...

class Check:
    kind: str
    label: Optional[str]
    immediate: bool
    enable: Value
    expr: Value
    clock: Optional[Value]
    edge: Optional[str]
    location: Optional[Location]

class Liveness:
    label: Optional[str]
    assume: bool
    signal: Value
    clock: Value
    edge: str
    location: Optional[Location]

class ScopeSignal:
    name: str
    path: str
    width: int
    signed: bool
    kind: str
    direction: Optional[str]

class Scope:
    path: str
    name: str
    module: str
    signals: list[ScopeSignal]
    children: list[Scope]
    def walk(self) -> list[Scope]: ...

class Netlist:
    @property
    def top(self) -> str: ...
    @property
    def inputs(self) -> list[Signal]: ...
    @property
    def outputs(self) -> list[Signal]: ...
    @property
    def states(self) -> list[Signal]: ...
    @property
    def num_values(self) -> int: ...
    def value(self, id: int) -> Value: ...
    def values(self) -> list[Value]: ...
    def find_ops(self, op: str) -> list[Value]: ...
    def input(self, name: str) -> Value: ...
    def output(self, name: str) -> Value: ...
    def signal(self, path: str) -> Value: ...
    def registers(self) -> list[Register]: ...
    def memories(self) -> list[Memory]: ...
    def checks(self) -> list[Check]: ...
    def liveness(self) -> list[Liveness]: ...
    def dump(self) -> str: ...
    def to_btor2(
        self,
        *,
        trace_outputs: bool = False,
        trace_marker: Optional[str] = None,
        name_prefix: Optional[str] = None,
        covers: bool = False,
        both_edges: bool = False,
        clocks: Sequence[tuple[str, int, int]] = ...,
    ) -> tuple[str, list[str]]: ...
    def to_aiger(
        self,
        *,
        binary: bool = True,
        name_prefix: Optional[str] = None,
        covers: bool = False,
        both_edges: bool = False,
        clocks: Sequence[tuple[str, int, int]] = ...,
    ) -> tuple[Union[bytes, str], list[str]]: ...
    def to_yosys_json(
        self, *, checks: bool = True, src_attributes: bool = True
    ) -> tuple[str, list[str]]: ...
    @property
    def properties(self) -> list[tuple[str, str, bool]]: ...

class Package:
    name: str
    imports: list[str]
    typedefs: list[str]
    location: Location
    span: SourceSpan

class Property:
    name: str
    ty: str
    type_class: Optional[str]
    visibility: str
    is_static: bool
    is_const: bool
    is_rand: bool
    is_virtual_interface: bool
    location: Location

class MethodArgument:
    name: str
    ty: str
    canonical_type: str
    type_class: Optional[str]
    direction: str
    shape: str
    location: Location

class Method:
    name: str
    visibility: str
    is_task: bool
    is_virtual: bool
    is_pure: bool
    is_static: bool
    is_extern: bool
    is_builtin: bool
    return_type: str
    returns_void: bool
    calls_super_new: bool
    arguments: list[MethodArgument]
    location: Location
    span: SourceSpan

class Class:
    name: str
    scope: str
    base_name: str
    base: Optional[str]
    extra_base_names: list[str]
    implements: list[str]
    imports: list[str]
    lineage: list[str]
    is_virtual: bool
    is_parameterized: bool
    is_library: bool
    is_interface: bool
    location: Location
    span: SourceSpan
    properties: list[Property]
    methods: list[Method]
    constraints: list[str]
    typedefs: list[str]

class Design:
    @property
    def files(self) -> list[str]: ...
    @property
    def classes(self) -> list[Class]: ...
    @property
    def packages(self) -> list[Package]: ...
    def find_class(self, name: str) -> Optional[Class]: ...
    def find_package(self, name: str) -> Optional[Package]: ...
    def all_ancestors(self, name: str) -> list[str]: ...
    def implemented_interfaces(self, name: str) -> list[str]: ...
    def derives_from(self, class_name: str, base_name: str) -> bool: ...
    def conforms_to_interface(self, class_name: str, interface_name: str) -> bool: ...

class Compilation:
    def __init__(
        self,
        files: Sequence[Union[str, PathLike[str]]] = ...,
        *,
        include_dirs: Sequence[Union[str, PathLike[str]]] = ...,
        defines: Optional[Mapping[str, Optional[object]]] = None,
        top: Sequence[str] = ...,
        params: Optional[Mapping[str, object]] = None,
        sources: Optional[Mapping[str, str]] = None,
        single_unit: bool = False,
        separate_units: bool = False,
        vcs_compat: bool = False,
        record_unknown_macro_uses: bool = False,
        black_box_modules: Sequence[str] = ...,
    ) -> None: ...
    @staticmethod
    def from_source(text: str, name: str = "source.sv") -> Compilation: ...
    @staticmethod
    def from_args(args: Sequence[str]) -> Compilation: ...
    @property
    def trees(self) -> list[SyntaxTree]: ...
    @property
    def tops(self) -> list[str]: ...
    @property
    def has_syntax_errors(self) -> bool: ...
    def diagnostics(self) -> list[Diagnostic]: ...
    def scope_tree(self) -> list[Scope]: ...
    def hierarchy(self) -> list[str]: ...
    def design(self) -> Design: ...
    def lower_netlist(
        self,
        *,
        top: Optional[str] = None,
        max_loop_iters: int = 65536,
        blast_memories_up_to: Optional[int] = None,
        allow_four_state_ops: bool = False,
        cut_points: Sequence[str] = ...,
        black_box_modules: Sequence[str] = ...,
        black_box_instances: Sequence[str] = ...,
        skip_initial_checks: bool = False,
        isunknown_is_false: bool = False,
        compile_properties: bool = False,
        skip_cycles: int = 0,
        precondition_covers: bool = False,
        witness_covers: bool = False,
    ) -> Netlist: ...
