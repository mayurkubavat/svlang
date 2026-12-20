"""Type stubs for the native `_pysvlang` extension module.

Keep every symbol, attribute, and signature in lockstep with the Rust PyO3
exports under `crates/svlang-py/src/`.
"""

import builtins
from os import PathLike
from typing import Optional, Sequence, Union

__version__: str
SYNTAX_KINDS: list[str]
TOKEN_KINDS: list[str]
NET_OPS: list[str]
VALUE_KINDS: list[str]

class SvlangError(Exception):
    """Raised when svlang cannot read, compile, or export its inputs."""

class LowerError(SvlangError):
    """Raised when a design cannot be lowered to a word-level RTL netlist.

    Attributes:
        diagnostics: Lowering diagnostics describing why lowering failed.
        unsupported: True when the design is legal SystemVerilog using a
            construct outside the synthesizable/formal netlist subset.

    """

    diagnostics: list[NetlistDiagnostic]
    unsupported: bool

class Location:
    """A 1-based source position with optional macro expansion provenance.

    For tokens produced by macro expansion, ``file``, ``line``, and ``column``
    identify where the text was written while ``expansion_file`` and
    ``expansion_line`` identify the outermost macro invocation site.

    Attributes:
        file: File path or virtual name where the source text was written.
        line: 1-based line number (0 when unknown).
        column: 1-based byte column (0 when unknown).
        expansion_file: Outermost macro invocation file path, or None.
        expansion_line: Outermost macro invocation 1-based line number, or None.

    """

    file: str
    line: int
    column: int
    expansion_file: Optional[str]
    expansion_line: Optional[int]

class SourceSpan:
    """Half-open byte and 1-based line/column span covering a syntax construct.

    Attributes:
        file: Source file path where the span was written.
        start_line: Inclusive 1-based start line number.
        start_column: Inclusive 1-based start byte column.
        end_line: Exclusive 1-based end line number.
        end_column: Exclusive 1-based end byte column.
        start_offset: Inclusive UTF-8 byte offset within ``file``.
        end_offset: Exclusive UTF-8 byte offset within ``file``.
        expansion_file: Outermost macro expansion file path, or None.
        expansion_line: Outermost macro expansion 1-based line number, or None.

    """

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
    def byte_len(self) -> int:
        """Byte length of the span (0 when empty or unknown)."""

class MacroDef:
    """A `` `define `` macro definition recorded by the preprocessor.

    Attributes:
        name: Macro identifier without the leading backtick.
        file: Source file path containing the definition.
        line: 1-based line number of the definition.
        column: 1-based byte column of the definition.
        params: Formal parameter names for function-like macros, or None.
        body: Whitespace-joined replacement token body.

    """

    name: str
    file: str
    line: int
    column: int
    params: Optional[list[str]]
    body: str

class MacroUse:
    """A macro invocation (or `` `undef ``) recorded in source text.

    Attributes:
        name: Invoked macro identifier without the leading backtick.
        file: Source file path containing the invocation.
        line: 1-based start line number of the invocation.
        column: 1-based start byte column of the invocation.
        end_line: 1-based end line of a function-like call, or None.
        end_column: 1-based end byte column of a function-like call, or None.
        function_like: True when invoked with a parenthesized argument list.
        defined: True when the macro was defined at the point of use.
        args: Raw argument text strings passed to a function-like call.

    """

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
    """An inactive conditional compilation branch skipped by the preprocessor.

    Attributes:
        file: Source file path containing the skipped branch.
        start_line: Inclusive 1-based start line number.
        start_column: Inclusive 1-based start byte column.
        end_line: Exclusive 1-based end line number.
        end_column: Exclusive 1-based end byte column.
        start_offset: Inclusive UTF-8 byte offset within ``file``.
        end_offset: Exclusive UTF-8 byte offset within ``file``.

    """

    file: str
    start_line: int
    start_column: int
    end_line: int
    end_column: int
    start_offset: int
    end_offset: int

class IncludeEdge:
    """A resolved `` `include `` directive edge encountered during preprocessing.

    Attributes:
        file: Source file path containing the include directive.
        line: 1-based line number of the directive.
        column: 1-based byte column of the directive.
        raw_name: Unresolved include spelling as written in source.
        target_file: Resolved path of the included file.

    """

    file: str
    line: int
    column: int
    raw_name: str
    target_file: str

def format_type(ty: str) -> str:
    """Canonicalize a SystemVerilog data type spelling.

    Args:
        ty: Raw SystemVerilog type text (for example, ``"bit [0:0]"``).

    Returns:
        Canonicalized type spelling (for example, ``"bit"``).

    """

def format_scoped_call(call: str) -> str:
    """Canonicalize a scoped SystemVerilog call expression.

    Args:
        call: Scoped call expression text.

    Returns:
        Normalized scoped call spelling with canonicalized type parameters.

    """

class Diagnostic:
    """A compiler diagnostic with 1-based source coordinates.

    Attributes:
        file: File path or in-memory source name.
        line: 1-based line number (0 when unknown).
        column: 1-based byte column (0 when reported at a macro expansion).
        stage: Pipeline stage (``"filelist"``, ``"preprocessor"``,
            ``"parser"``, or ``"semantic"``).
        severity: Severity level (``"error"`` or ``"warning"``).
        message: Diagnostic message text.

    """

    file: str
    line: int
    column: int
    stage: str
    severity: str
    message: str

class SyntaxError:
    """A parse error recorded inside a ``SyntaxTree``.

    Attributes:
        message: Human-readable parse error message.
        location: Source location of the offending token, or None.

    """

    message: str
    location: Optional[Location]

class Token:
    """A leaf token of a lossless concrete syntax tree."""

    @property
    def kind(self) -> str:
        """Lexer token kind (one of ``TOKEN_KINDS``)."""

    @property
    def text(self) -> str:
        """Token text without leading trivia."""

    @property
    def leading_trivia(self) -> str:
        """Whitespace, comments, and directives written immediately before."""

    @property
    def from_macro(self) -> bool:
        """True when the token was produced by a macro expansion."""

    @property
    def index(self) -> int:
        """Zero-based index of this token within its syntax tree."""

    @property
    def location(self) -> Optional[Location]:
        """Source position of this token, or None if unavailable."""

class SyntaxNode:
    """A node in a lossless concrete syntax tree."""

    @property
    def kind(self) -> str:
        """Syntax kind name (one of ``SYNTAX_KINDS``)."""

    @property
    def id(self) -> int:
        """Stable numeric index of this node within its tree."""

    @property
    def tree(self) -> SyntaxTree:
        """The ``SyntaxTree`` this node belongs to."""

    @property
    def children(self) -> list[Union[SyntaxNode, Token]]:
        """Direct child nodes and tokens in source order."""

    @property
    def child_nodes(self) -> list[SyntaxNode]:
        """Direct child nodes only, in source order."""

    @property
    def tokens(self) -> list[Token]:
        """All tokens covered by this subtree, in source order."""

    @property
    def text(self) -> str:
        """Exact source text covered by this node, trivia included."""

    @property
    def bare_text(self) -> str:
        """Tokens under this node joined without trivia."""

    @property
    def location(self) -> Optional[Location]:
        """Source position of the node's first token, or None if empty."""

    @property
    def span(self) -> Optional[SourceSpan]:
        """Resolved start-to-end ``SourceSpan`` covering this node, or None."""

    def child(self, kind: str) -> Optional[SyntaxNode]:
        """Return the first direct child node matching ``kind``.

        Args:
            kind: Syntax kind name from ``SYNTAX_KINDS``.

        Returns:
            Matching direct child ``SyntaxNode``, or None if absent.

        Raises:
            ValueError: If ``kind`` is not in ``SYNTAX_KINDS``.

        """

    def walk(self) -> list[SyntaxNode]:
        """Return this node and all descendant nodes in preorder."""

    def find_all(self, kind: str) -> list[SyntaxNode]:
        """Return every node of ``kind`` in this subtree in preorder.

        Args:
            kind: Syntax kind name from ``SYNTAX_KINDS``.

        Returns:
            List of matching ``SyntaxNode`` instances (including ``self``).

        Raises:
            ValueError: If ``kind`` is not in ``SYNTAX_KINDS``.

        """

class SyntaxTree:
    """Lossless concrete syntax tree of a single compilation unit."""

    @property
    def root(self) -> SyntaxNode:
        """The ``SourceFile`` root node of this tree."""

    @property
    def files(self) -> list[str]:
        """All files read while preprocessing this unit, including headers."""

    @property
    def errors(self) -> list[SyntaxError]:
        """Parse errors recorded in token order."""

    @property
    def is_library(self) -> bool:
        """True if this tree came from a ``-v``/``-y`` library unit."""

    @property
    def macro_defs(self) -> list[MacroDef]:
        """Macro definitions encountered while preprocessing this unit."""

    @property
    def macro_uses(self) -> list[MacroUse]:
        """Macro invocations (and `` `undef ``) encountered in source text."""

    @property
    def skipped_ranges(self) -> list[SkippedRange]:
        """Inactive conditional compilation branches skipped in this unit."""

    @property
    def includes(self) -> list[IncludeEdge]:
        """Resolved `` `include `` edges encountered in this unit."""

    def preorder(self) -> list[SyntaxNode]:
        """Return every syntax node in this tree in preorder."""

    def tokens(self) -> list[Token]:
        """Return every token in this tree in source order."""

    def file_text(self, index: int = 0) -> str:
        """Rebuild the source text of file ``index`` from the tree's leaves.

        Args:
            index: Index into ``self.files`` (defaults to ``0``).

        Returns:
            Reconstructed file text.

        Raises:
            ValueError: If ``index`` is out of range for ``self.files``.

        """

    def dump(self) -> str:
        """Return an indented human-readable dump of the syntax tree."""

    def __len__(self) -> int:
        """Return the total number of syntax nodes in this tree."""

class Signal:
    """Summary descriptor for a top-level netlist port or state register.

    Attributes:
        name: Port name or hierarchical register name.
        width: Bit width of the signal.
        signed: True when the signal has signed arithmetic semantics.

    """

    name: str
    width: int
    signed: bool

class NetlistDiagnostic:
    """Diagnostic explaining why a design could not be lowered to a netlist.

    Attributes:
        file: Source file path associated with the diagnostic.
        line: 1-based line number (0 when unknown).
        column: 1-based byte column (0 when unknown).
        message: Human-readable lowering error message.
        unsupported: True when the construct is legal SystemVerilog outside the
            supported netlist subset.

    """

    file: str
    line: int
    column: int
    message: str
    unsupported: bool

class Value:
    """A node in a netlist's topologically sorted word-level value DAG."""

    @property
    def id(self) -> int:
        """Dense value index (``Netlist.value(id)``); operands have smaller ids."""

    @property
    def width(self) -> int:
        """Bit width of this value."""

    @property
    def signed(self) -> bool:
        """True when this value uses two's-complement signed semantics."""

    @property
    def four_state(self) -> bool:
        """True when this value can carry 4-state ``x`` or ``z`` bits."""

    @property
    def kind(self) -> str:
        """Node kind (one of ``VALUE_KINDS``)."""

    @property
    def op(self) -> Optional[str]:
        """Operator name for ``Op``/``Sampled`` nodes, or None otherwise."""

    def op_params(self) -> dict[str, Union[int, bool, str]]:
        """Return side-band parameters attached to an operator or sampled node.

        Returns:
            Dictionary of operator parameters (for example ``{"hi": 7, "lo": 4}``
            for ``"Slice"`` or ``{"depth": 2}`` for ``"Past"``), or ``{}``.

        """

    def operands(self) -> list[Value]:
        """Return operand values this node depends on, in operator order."""

    @property
    def name(self) -> Optional[str]:
        """Hierarchical signal name when associated with one, or None."""

    @property
    def bits(self) -> Optional[str]:
        """MSB-first bit string (``0``, ``1``, ``x``, ``z``) for ``Const`` nodes."""

    @property
    def int(self) -> Optional[builtins.int]:
        """Unsigned integer value for non-empty 2-state ``Const`` nodes, or None."""

    @property
    def register(self) -> Optional[Register]:
        """Owning ``Register`` for ``StateOut`` values, or None."""

    @property
    def memory(self) -> Optional[Memory]:
        """Target ``Memory`` for ``MemRead`` values, or None."""

    @property
    def location(self) -> Optional[Location]:
        """Originating source location when known, or None."""

    def __eq__(self, other: object) -> bool:
        """Return True if ``other`` refers to the same value in the same netlist."""

    def __hash__(self) -> builtins.int:
        """Return a hash consistent with ``__eq__``."""

class Register:
    """A flip-flop or level-sensitive latch in a lowered ``Netlist``."""

    @property
    def name(self) -> str:
        """Hierarchical register or slice name."""

    @property
    def width(self) -> int:
        """Bit width of the register or latch."""

    @property
    def signed(self) -> bool:
        """True when the register has signed arithmetic semantics."""

    @property
    def is_latch(self) -> bool:
        """True for a level-sensitive latch; False for a flip-flop."""

    @property
    def clock(self) -> Optional[Value]:
        """Clock signal value for a flip-flop, or None for a latch."""

    @property
    def edge(self) -> Optional[str]:
        """Clock edge (``"posedge"`` or ``"negedge"``), or None for a latch."""

    @property
    def async_reset(self) -> Optional[tuple[Value, bool, Value]]:
        """Async reset tuple ``(signal, active_high, value)``, or None."""

    @property
    def latch_enable(self) -> Optional[Value]:
        """Transparent enable value for a latch, or None for a flip-flop."""

    @property
    def init(self) -> Optional[str]:
        """Initial bit-string value (see ``Value.bits``), or None."""

    @property
    def next(self) -> Value:
        """Next-state (or latched data) value driven into this state element."""

    @property
    def out(self) -> Value:
        """Current-state output value read by downstream logic."""

    @property
    def location(self) -> Optional[Location]:
        """Source location of the driving sequential block, or None."""

    def __eq__(self, other: object) -> bool:
        """Return True if ``other`` refers to the same register in this netlist."""

    def __hash__(self) -> int:
        """Return a hash consistent with ``__eq__``."""

class MemoryWrite:
    """A write port on a netlist ``Memory``.

    Attributes:
        clock: Write clock value, or None for an unclocked write port.
        edge: Clock edge (``"posedge"`` or ``"negedge"``), or None.
        addr: Zero-based word address value relative to ``Memory.low_index``.
        data: Word value written on an active write.
        enable: 1-bit write-enable value.

    """

    clock: Optional[Value]
    edge: Optional[str]
    addr: Value
    data: Value
    enable: Value

class Memory:
    """An unpacked array kept as a memory in a lowered ``Netlist``."""

    @property
    def name(self) -> str:
        """Hierarchical name of the memory array."""

    @property
    def width(self) -> int:
        """Bit width of each memory word."""

    @property
    def depth(self) -> int:
        """Number of words in the memory."""

    @property
    def low_index(self) -> int:
        """Lowest declared array index corresponding to physical word 0."""

    @property
    def signed(self) -> bool:
        """True when each word has signed arithmetic semantics."""

    def init(self) -> list[tuple[int, str]]:
        """Return initialized words as ``(word_index, bits)`` pairs."""

    def writes(self) -> list[MemoryWrite]:
        """Return write ports in source priority order (last write wins)."""

    def __eq__(self, other: object) -> bool:
        """Return True if ``other`` refers to the same memory in this netlist."""

    def __hash__(self) -> int:
        """Return a hash consistent with ``__eq__``."""

class Check:
    """A safety assertion, assumption, or cover check in a lowered ``Netlist``.

    Attributes:
        kind: Check kind (``"assert"``, ``"assume"``, or ``"cover"``).
        label: Statement label or hierarchical property name, or None.
        immediate: True for immediate checks; False for compiled properties.
        enable: 1-bit guard value indicating when the check is active.
        expr: 1-bit checked predicate value.
        clock: Clock signal value, or None when checked every step.
        edge: Clock edge (``"posedge"`` or ``"negedge"``), or None.
        location: Source location of the check statement, or None.

    """

    kind: str
    label: Optional[str]
    immediate: bool
    enable: Value
    expr: Value
    clock: Optional[Value]
    edge: Optional[str]
    location: Optional[Location]

class Liveness:
    """A liveness or fairness obligation compiled from a concurrent property.

    Attributes:
        label: Hierarchical property label, or None.
        assume: True for a fairness assumption; False for an assertion.
        signal: 1-bit acceptance signal sampled on ``clock``/``edge``.
        clock: 1-bit clock value governing the liveness obligation.
        edge: Clock edge (``"posedge"`` or ``"negedge"``).
        location: Originating source location, or None.

    """

    label: Optional[str]
    assume: bool
    signal: Value
    clock: Value
    edge: str
    location: Optional[Location]

class ScopeSignal:
    """A signal, port, parameter, or genvar declared inside a ``Scope``.

    Attributes:
        name: Unqualified declaration name.
        path: Full hierarchical path (for example, ``"top.u0.q"``).
        width: Bit width (0 for non-bit-vector declarations).
        signed: True when the declaration has signed semantics.
        kind: Kind string (``"port"``, ``"var"``, ``"net"``, ``"param"``,
            or ``"genvar"``).
        direction: Port direction (``"input"``, ``"output"``, ``"inout"``,
            or ``"ref"``), or None for non-ports.

    """

    name: str
    path: str
    width: int
    signed: bool
    kind: str
    direction: Optional[str]

class Scope:
    """An elaborated module/interface instance or generate block scope.

    Attributes:
        path: Full hierarchical path (for example, ``"top.g[0].u0"``).
        name: Instance or block name within its parent scope.
        module: Instantiated module/interface name, or ``"$generate"``.
        signals: Signals, ports, parameters, and genvars declared in this scope.
        children: Direct child scopes nested inside this scope.

    """

    path: str
    name: str
    module: str
    signals: list[ScopeSignal]
    children: list[Scope]
    def walk(self) -> list[Scope]:
        """Return this scope and every descendant scope in depth-first order."""

class Netlist:
    """A lowered word-level RTL netlist with formal and synthesis exporters."""

    @property
    def top(self) -> str:
        """Top module name of the lowered netlist."""

    @property
    def inputs(self) -> list[Signal]:
        """Primary top-level input ports."""

    @property
    def outputs(self) -> list[Signal]:
        """Primary top-level output ports."""

    @property
    def states(self) -> list[Signal]:
        """Summary descriptors for all flip-flops and latches."""

    @property
    def num_values(self) -> int:
        """Total number of nodes in the value DAG."""

    def value(self, id: int) -> Value:
        """Return the ``Value`` at index ``id``.

        Args:
            id: Zero-based value index (``0 <= id < num_values``).

        Returns:
            The requested ``Value`` handle.

        Raises:
            IndexError: If ``id`` is out of range.

        """

    def values(self) -> list[Value]:
        """Return every ``Value`` in topological order."""

    def find_ops(self, op: str) -> list[Value]:
        """Return all values whose operator equals ``op``.

        Args:
            op: Operator name from ``NET_OPS``.

        Returns:
            Matching ``Value`` nodes in topological order.

        Raises:
            ValueError: If ``op`` is not in ``NET_OPS``.

        """

    def input(self, name: str) -> Value:
        """Return the ``Value`` for top-level input port ``name``.

        Args:
            name: Top-level input port name.

        Returns:
            The input ``Value``.

        Raises:
            KeyError: If no top-level input with ``name`` exists.

        """

    def output(self, name: str) -> Value:
        """Return the ``Value`` driving top-level output port ``name``.

        Args:
            name: Top-level output port name.

        Returns:
            The driving ``Value``.

        Raises:
            KeyError: If no top-level output with ``name`` exists.

        """

    def signal(self, path: str) -> Value:
        """Return the ``Value`` recorded for hierarchical signal ``path``.

        Args:
            path: Hierarchical signal path (for example, ``"top.u0.sum"``).

        Returns:
            The corresponding ``Value``.

        Raises:
            KeyError: If no trace entry exists for ``path``.

        """

    def registers(self) -> list[Register]:
        """Return all flip-flops and latches as ``Register`` handles."""

    def memories(self) -> list[Memory]:
        """Return all array memories preserved in the netlist."""

    def checks(self) -> list[Check]:
        """Return immediate checks and compiled concurrent property checks."""

    def liveness(self) -> list[Liveness]:
        """Return compiled liveness and fairness obligations."""

    def dump(self) -> str:
        """Return the netlist in svlang's readable text format."""

    def to_btor2(
        self,
        *,
        trace_outputs: bool = False,
        trace_marker: Optional[str] = None,
        name_prefix: Optional[str] = None,
        covers: bool = False,
        both_edges: bool = False,
        clocks: Sequence[tuple[str, int, int]] = ...,
    ) -> tuple[str, list[str]]:
        """Export the netlist as a Btor2 transition system.

        Args:
            trace_outputs: Append output lines for named combinational nets.
            trace_marker: Comment marker preceding trace outputs.
            name_prefix: Prefix for synthesized inputs and history registers.
            covers: Emit cover checks as ``bad`` states reached on cover hit.
            both_edges: Model designs using both edges of a single clock with
                two model steps per cycle.
            clocks: Multi-clock schedule entries ``(input, half_period, phase)``.

        Returns:
            Tuple ``(btor2_text, notes)`` where ``notes`` describes omissions.

        Raises:
            SvlangError: If the netlist cannot be modelled accurately in Btor2.

        """

    def to_aiger(
        self,
        *,
        binary: bool = True,
        name_prefix: Optional[str] = None,
        covers: bool = False,
        both_edges: bool = False,
        clocks: Sequence[tuple[str, int, int]] = ...,
    ) -> tuple[Union[bytes, str], list[str]]:
        """Bit-blast and export the netlist in AIGER 1.9 format.

        Args:
            binary: Return binary ``bytes`` (``.aig``) when True, or ASCII
                ``str`` (``.aag``) when False.
            name_prefix: Prefix for synthesized inputs and history registers.
            covers: Emit cover checks as bad states.
            both_edges: Model designs using both edges of a single clock.
            clocks: Multi-clock schedule entries ``(input, half_period, phase)``.

        Returns:
            Tuple ``(aiger_data, notes)`` where ``notes`` describes omissions.

        Raises:
            SvlangError: If memories remain unblasted or lowering fails.

        """

    def to_yosys_json(
        self, *, checks: bool = True, src_attributes: bool = True
    ) -> tuple[str, list[str]]:
        """Export the netlist as Yosys word-level JSON.

        Args:
            checks: Emit ``$assert``/``$assume``/``$cover`` cells when True.
            src_attributes: Include ``src`` location attributes when True.

        Returns:
            Tuple ``(json_text, notes)`` where ``notes`` describes omissions.

        Raises:
            SvlangError: If the netlist contains constructs without a Yosys form.

        """

    @property
    def properties(self) -> list[tuple[str, str, bool]]:
        """Concurrent properties as ``(hierarchical_name, kind, compiled)``."""

class Package:
    """A SystemVerilog package definition in the OOP semantic model.

    Attributes:
        name: Declared package name.
        imports: Package import clauses inside this package.
        typedefs: Typedef names declared directly in this package.
        location: Source location of the package declaration.
        span: Source span covering the full package declaration.

    """

    name: str
    imports: list[str]
    typedefs: list[str]
    location: Location
    span: SourceSpan

class Property:
    """A data property declared on a SystemVerilog class.

    Attributes:
        name: Declared property name.
        ty: Property type spelling as written in source.
        type_class: Resolved class name if typed as a known class, or None.
        visibility: Visibility (``"public"``, ``"protected"``, or ``"local"``).
        is_static: True when declared ``static``.
        is_const: True when declared ``const``.
        is_rand: True when declared ``rand`` or ``randc``.
        is_virtual_interface: True when holding a ``virtual`` interface handle.
        location: Source location of the property declaration.

    """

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
    """A formal argument of a SystemVerilog class method.

    Attributes:
        name: Formal argument name.
        ty: Argument type spelling as written in source.
        canonical_type: Canonicalized type spelling.
        type_class: Resolved class name when typed as a known class, or None.
        direction: Direction (``"input"``, ``"output"``, ``"inout"``, or
            ``"ref"``).
        shape: Container shape label (``"other"``, ``"dynamic_array"``,
            ``"queue"``, ``"associative_array"``, ``"fixed_unpacked_array"``,
            or ``"unpacked_struct"``).
        location: Source location of the argument declaration.

    """

    name: str
    ty: str
    canonical_type: str
    type_class: Optional[str]
    direction: str
    shape: str
    location: Location

class Method:
    """A function or task declared on a SystemVerilog class.

    Attributes:
        name: Method identifier.
        visibility: Visibility (``"public"``, ``"protected"``, or ``"local"``).
        is_task: True for a ``task``; False for a ``function``.
        is_virtual: True when declared ``virtual``.
        is_pure: True when declared ``pure virtual``.
        is_static: True when declared ``static``.
        is_extern: True when declared ``extern``.
        is_builtin: True for synthesized built-in methods.
        return_type: Return type spelling (empty for tasks or void functions).
        returns_void: True when returning ``void`` (or for tasks).
        calls_super_new: True when a constructor body calls ``super.new``.
        arguments: Ordered formal arguments.
        location: Source location of the method declaration.
        span: Source span covering the method declaration and body.

    """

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
    """A SystemVerilog ``class`` or ``interface class`` in the semantic model.

    Attributes:
        name: Unqualified class name.
        scope: Enclosing package or scope name (empty at root scope).
        base_name: Raw ``extends`` base name as written (empty if none).
        base: Resolved base class name, or None.
        extra_base_names: Additional ``extends`` names for interface classes.
        implements: Resolved ``interface class`` names implemented directly.
        imports: Package import clauses inside the class.
        lineage: Inheritance chain from this class up through base classes.
        is_virtual: True when declared ``virtual class``.
        is_parameterized: True when declaring type or value parameters.
        is_library: True when defined in a library compilation unit.
        is_interface: True when declared as an ``interface class``.
        location: Source location of the class declaration.
        span: Source span covering the full class declaration.
        properties: Data properties declared on this class.
        methods: Functions and tasks declared on this class.
        constraints: Constraint block names declared on this class.
        typedefs: Typedef names declared inside this class.

    """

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
    """Owned read-only IEEE 1800 OOP class and package semantic model."""

    @property
    def files(self) -> list[str]:
        """Files indexed by locations and spans in this design (index 0 is ``""``)."""

    @property
    def classes(self) -> list[Class]:
        """All ``class`` and ``interface class`` definitions in this design."""

    @property
    def packages(self) -> list[Package]:
        """All ``package`` definitions in this design."""

    def find_class(self, name: str) -> Optional[Class]:
        """Look up a class by unqualified or ``scope::name`` identifier.

        Args:
            name: Class name to look up.

        Returns:
            The matching ``Class``, or None if not found.

        """

    def find_package(self, name: str) -> Optional[Package]:
        """Look up a package by name.

        Args:
            name: Package name to look up.

        Returns:
            The matching ``Package``, or None if not found.

        """

    def all_ancestors(self, name: str) -> list[str]:
        """Return all transitive base and interface ancestors of ``name`` in BFS order.

        Args:
            name: Class name to query.

        Returns:
            List of ancestor class names, or an empty list if ``name`` is unknown.

        """

    def implemented_interfaces(self, name: str) -> list[str]:
        """Return every ``interface class`` implemented directly or transitively.

        Args:
            name: Class name to query.

        Returns:
            List of implemented interface class names.

        """

    def derives_from(self, class_name: str, base_name: str) -> bool:
        """Return True if ``class_name`` derives from (or equals) ``base_name``.

        Args:
            class_name: Candidate derived class name.
            base_name: Candidate base class name.

        Returns:
            True when ``class_name`` is ``base_name`` or inherits from it.

        """

    def conforms_to_interface(self, class_name: str, interface_name: str) -> bool:
        """Return True if ``class_name`` implements ``interface_name``.

        Args:
            class_name: Candidate implementing class name.
            interface_name: Target ``interface class`` name.

        Returns:
            True when ``class_name`` implements ``interface_name`` directly or
            through any ancestor.

        """

class Compilation:
    """Parsed SystemVerilog sources ready for diagnostics, elab, and lowering."""

    def __init__(
        self,
        files: Sequence[Union[str, PathLike[str]]] = ...,
        *,
        include_dirs: Sequence[Union[str, PathLike[str]]] = ...,
        defines: Optional[dict[str, Optional[object]]] = None,
        top: Sequence[str] = ...,
        params: Optional[dict[str, object]] = None,
        sources: Optional[dict[str, str]] = None,
        single_unit: bool = False,
        separate_units: bool = False,
        vcs_compat: bool = False,
        record_unknown_macro_uses: bool = False,
        black_box_modules: Sequence[str] = ...,
    ) -> None:
        """Parse SystemVerilog files and optional in-memory sources.

        Args:
            files: Source file paths to read from disk.
            include_dirs: Search directories for `` `include `` directives.
            defines: Preprocessor macros mapping name to value (``None`` for a
                bare ``+define+NAME``).
            top: Explicit top module names (inferred when omitted).
            params: Top-level parameter overrides equivalent to ``-Gname=val``.
            sources: Virtual file names mapped to in-memory source text
                compiled after ``files``.
            single_unit: Compile all inputs in one shared compilation unit.
            separate_units: Isolate each file in its own compilation unit so
                macro definitions do not leak across files.
            vcs_compat: Enable compatibility parsing for legacy extensions
                such as wildcard equality operators (``=?=``).
            record_unknown_macro_uses: Retain undefined macro invocations in
                ``SyntaxTree.macro_uses``.
            black_box_modules: Module names treated as black boxes during
                elaboration.

        Raises:
            SvlangError: If an input file cannot be read or compiled.
            ValueError: If a parameter in ``params`` has value ``None``.

        """

    @staticmethod
    def from_source(text: str, name: str = "source.sv") -> Compilation:
        """Parse a single in-memory SystemVerilog source string.

        Args:
            text: SystemVerilog source text.
            name: Virtual filename reported in locations and diagnostics.

        Returns:
            A compiled ``Compilation`` object.

        """

    @staticmethod
    def from_args(args: Sequence[str]) -> Compilation:
        """Compile simulator-style command-line arguments.

        Supports source files, ``+incdir+``, ``+define+``, ``-f``/``-F``
        filelists, ``-v``/``-y`` libraries, ``-top``, and ``-G``.

        Args:
            args: Command-line argument strings.

        Returns:
            A compiled ``Compilation`` object.

        Raises:
            SvlangError: If arguments or referenced files cannot be processed.

        """

    @property
    def trees(self) -> list[SyntaxTree]:
        """Parsed syntax trees, one per compilation unit (including libraries)."""

    @property
    def tops(self) -> list[str]:
        """Explicit top module names, or an empty list when tops are inferred."""

    @property
    def has_syntax_errors(self) -> bool:
        """True when any tree contains preprocessor or parser errors."""

    def diagnostics(self) -> list[Diagnostic]:
        """Return all filelist, preprocessor, parser, semantic, and elab diagnostics."""

    def scope_tree(self) -> list[Scope]:
        """Return elaborated scope trees, one root ``Scope`` per top module."""

    def hierarchy(self) -> list[str]:
        """Return formatted elaborated instance hierarchy and parameter lines."""

    def design(self) -> Design:
        """Return the owned IEEE 1800 OOP class and package semantic model."""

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
    ) -> Netlist:
        """Elaborate and lower the design to a word-level RTL ``Netlist``.

        Args:
            top: Explicit top module name to lower (defaults to inferred top).
            max_loop_iters: Maximum procedural loop unroll iteration budget.
            blast_memories_up_to: Bit-blast memories with at most this many
                words into registers (None keeps all memories as arrays).
            allow_four_state_ops: Preserve 4-state operators instead of rejecting
                them during lowering.
            cut_points: Hierarchical signal paths turned into free inputs.
            black_box_modules: Module names whose bodies are skipped while
                keeping ports and freeing outputs.
            black_box_instances: Hierarchical instance paths treated as black
                boxes.
            skip_initial_checks: Omit immediate checks inside ``initial`` blocks.
            isunknown_is_false: Treat ``$isunknown(...)`` as constant ``1'b0``.
            compile_properties: Compile concurrent SVA properties into checks
                and liveness obligations.
            skip_cycles: Suppress property attempts starting in the first N
                clock ticks.
            precondition_covers: Emit vacuity/precondition cover checks for
                compiled implication properties.
            witness_covers: Emit witness cover checks for compiled assertions.

        Returns:
            The lowered ``Netlist``.

        Raises:
            LowerError: If lowering fails or encounters unsupported constructs.

        """
