//! The correctness rules: the Rust twins of `cpp/src/rules/correctness/`, one file per rule,
//! tested by `testdata/rules/<area>/<ID>/`.

use crate::profile::*;
use crate::{Check, Rule, Severity};

mod assignment_in_expression;
mod bit_select_out_of_bounds;
mod case_without_default;
mod casex_prohibited;
mod casez_variable_item;
mod combinational_clock_gate;
mod equality_with_xz;
mod four_state_to_two_state_assign;
mod fsm_deadlock_state;
mod fsm_unreachable_state;
mod identical_branches;
mod inferred_latch_in_comb;
mod integer_division_to_real;
mod intra_assignment_delay;
mod mismatched_field_in_copy_compare;
mod missing_return_path;
mod missing_timescale_in_module;
mod mixed_reset_polarity;
mod modifying_loop_index_inside_for;
mod non_blocking_in_function;
mod non_exhaustive_enum_case;
mod non_short_circuit_logical;
mod off_by_one_queue_index;
mod part_select_reversed;
mod partial_reset_in_always_ff;
mod port_width_mismatch;
mod procedural_assignment_as_sub_expression;
mod real_equality;
mod repeated_else_if_condition;
mod self_assignment;
mod self_comparison;
mod streaming_concatenation_size_mismatch;
mod suspicious_argument_order;
mod tautological_check_compare;
mod timescale_precision_mismatch;
mod two_state_rtl_port;
mod uninitialized_local_read;
mod unsized_literal_in_concat;
mod unsynchronized_cdc_crossing;
mod unwritten_output_argument;

/// Every rule of this category.
pub(crate) fn rules() -> Vec<Rule> {
    vec![
        Rule { id: "SVL-COR-007", name: "OffByOneQueueIndex", category: "Correctness", severity: Severity::Error, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: false, about: "Detects out-of-bounds off-by-one queue and dynamic array indexing (e.g. 'q[q.size()]'). SystemVerilog silently returns uninitialized 'x/0 instead of raising an exception.", check: Check::Syntax(off_by_one_queue_index::off_by_one_index),
        },
        Rule { id: "SVL-COR-008", name: "IdenticalBranches", category: "Correctness", severity: Severity::Warning, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: false, about: "Flags if/else and case branches whose bodies are token-identical to an earlier branch of the same statement (clang-tidy bugprone-branch-clone, Sonar S1871).", check: Check::Syntax(identical_branches::identical_branches),
        },
        Rule { id: "SVL-COR-009", name: "RepeatedElseIfCondition", category: "Correctness", severity: Severity::Warning, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: false, about: "Flags a condition that repeats an earlier condition of the same if/else-if chain, which makes the later branch dead (Sonar S1862).", check: Check::Syntax(repeated_else_if_condition::repeated_else_if),
        },
        Rule { id: "SVL-COR-010", name: "SelfAssignment", category: "Correctness", severity: Severity::Warning, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: false, about: "Flags 'x = x' assignments, typically a constructor or setter whose argument shadows the property it was meant to set (clang-tidy bugprone-self-assignment, Sonar S1656).", check: Check::Syntax(self_assignment::self_assignment) },
        Rule { id: "SVL-COR-011", name: "MismatchedFieldInCopyCompare", category: "Correctness", severity: Severity::Error, profiles: SOUNDNESS, guidelines: &["MG-4.4"], experimental: false, native: false, about: "In do_copy/do_compare and similar field-wise methods, flags a field of this object paired with a differently named field of the other object when the matching field exists.", check: Check::Syntax(mismatched_field_in_copy_compare::mismatched_field),
        },
        Rule { id: "SVL-COR-012", name: "IntegerDivisionToReal", category: "Correctness", severity: Severity::Warning, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: false, about: "Flags integer divisions whose result is used as a real value, which truncates before the conversion (Sonar S2184, SpotBugs ICAST_IDIV_CAST_TO_DOUBLE).", check: Check::Syntax(integer_division_to_real::integer_division_to_real),
        },
        Rule { id: "SVL-COR-013", name: "RealEquality", category: "Correctness", severity: Severity::Warning, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: false, about: "Flags == and != on real or shortreal operands, except against an exact zero (Sonar S1244, clang-tidy float equality).", check: Check::Syntax(real_equality::real_equality) },
        Rule { id: "SVL-COR-014", name: "SuspiciousArgumentOrder", category: "Correctness", severity: Severity::Warning, profiles: SOUNDNESS, guidelines: &["MG-2.4"], experimental: false, native: false, about: "Flags positional calls where an argument's name matches a different parameter of the callee, such as write(len, addr) for write(addr, len) (clang-tidy readability-suspicious-call-argument, Sonar S2234).", check: Check::Syntax(suspicious_argument_order::suspicious_argument_order),
        },
        Rule { id: "SVL-COR-001", name: "TautologicalCheckCompare", category: "Correctness", severity: Severity::Error, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: false, about: "Detects tautological comparison between identical expressions (e.g. 'act_pkt.data == act_pkt.data'). Self-comparisons in scoreboards and checks always evaluate to true, masking hardware bugs.", check: Check::Syntax(tautological_check_compare::tautological_compare),
        },
        Rule { id: "SVL-COR-002", name: "NonShortCircuitLogical", category: "Correctness", severity: Severity::Warning, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: false, about: "Disallows using bitwise AND ('&') or bitwise OR ('|') instead of logical short-circuiting operators ('&&', '||') inside conditional statements.", check: Check::Syntax(non_short_circuit_logical::non_short_circuit),
        },
        Rule { id: "RTL-DAT-001", name: "CaseWithoutDefault", category: "RTL", severity: Severity::Warning, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: false, about: "Flags 'case', 'casex', and 'casez' statements that lack an explicit 'default:' fallback branch.", check: Check::Syntax(case_without_default::case_without_default),
        },
        Rule { id: "SVL-COR-003", name: "AssignmentInExpression", category: "Correctness", severity: Severity::Warning, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: false, about: "Disallows assignment expressions ('=' or compound assignments) inside conditional predicates or loop conditions.", check: Check::Syntax(assignment_in_expression::assignment_in_condition),
        },
        Rule { id: "SVL-COR-004", name: "SelfComparison", category: "Correctness", severity: Severity::Error, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: false, about: "Disallows self-comparisons where an operand is compared to itself (e.g. a == a), which tautologically evaluates to constant true or false.", check: Check::Syntax(self_comparison::self_comparison) },
        Rule { id: "RTL-DAT-002", name: "CasexProhibited", category: "RTL", severity: Severity::Error, profiles: SOUNDNESS, guidelines: &["MG-6.3"], experimental: false, native: false, about: "Disallows use of 'casex' statements. 'casex' treats unknown simulation 'x' values as wildcards, masking uninitialized logic bugs and timing errors.", check: Check::Syntax(casex_prohibited::casex_prohibited) },
        Rule { id: "SVL-COR-005", name: "ModifyingLoopIndexInsideFor", category: "Correctness", severity: Severity::Warning, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: false, about: "Flags modifications to the loop control variable inside a 'for' loop body. Mutating the loop index inside the body causes infinite loops, skipped iterations, and indexing errors.", check: Check::Syntax(modifying_loop_index_inside_for::loop_index_modified),
        },
        Rule { id: "SVL-COR-006", name: "ProceduralAssignmentAsSubExpression", category: "Correctness", severity: Severity::Warning, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: false, about: "Disallows embedded assignment expressions used as sub-expressions within conditionals or arithmetic operations.", check: Check::Syntax(procedural_assignment_as_sub_expression::assignment_sub_expr),
        },
        Rule { id: "SVL-COR-018", name: "IntraAssignmentDelay", category: "Correctness", severity: Severity::Error, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: false, about: "Disallows intra-assignment timing controls (e.g., a = #5 b; or a <= #5 b;) on procedural assignments. Intra-assignment delays cause simulation race conditions and are non-synthesizable.", check: Check::Syntax(intra_assignment_delay::intra_assignment_delay),
        },
        Rule { id: "RTL-FSM-001", name: "NonExhaustiveEnumCase", category: "RTL", severity: Severity::Warning, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: false, about: "Case statement switching over an enum type does not explicitly handle all declared enum variants while using a default: arm. Catch-all default arms silently swallow newly added specification states and mask FSM decoder bugs.", check: Check::Syntax(non_exhaustive_enum_case::non_exhaustive_enum_case),
        },
        Rule { id: "RTL-DAT-003", name: "EqualityWithXz", category: "RTL", severity: Severity::Error, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: false, about: "Detects equality ('==', '!=') checks against 4-state unknown literals ('x, 'z). Logical equality against unknowns evaluates to 'x (false in branch conditions), silently masking bugs. Use case equality ('===', '!==') instead.", check: Check::Syntax(equality_with_xz::equality_with_xz) },
        Rule { id: "RTL-DAT-004", name: "BitSelectOutOfBounds", category: "RTL", severity: Severity::Error, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: false, about: "Detects static out-of-bounds bit or element selects on vectors and arrays with fixed ranges. SystemVerilog silently returns 'x for out-of-bounds accesses without crashing, causing silent data corruption.", check: Check::Syntax(bit_select_out_of_bounds::bit_select_out_of_bounds),
        },
        Rule { id: "RTL-DAT-005", name: "UnsizedLiteralInConcat", category: "RTL", severity: Severity::Warning, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: false, about: "Disallow unbased unsized integer literals inside concatenations ({1, 0, data}). Per IEEE 1800 § 11.4.12, unbased constants expand to 32 bits each, causing unintended vector widening.", check: Check::Syntax(unsized_literal_in_concat::unsized_in_concat),
        },
        Rule { id: "RTL-DAT-006", name: "PartSelectReversed", category: "RTL", severity: Severity::Error, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: false, about: "Detects reversed or inverted part-select slicing on vectors (e.g. vec[0:7] on logic [7:0] vec). Part-select slicing bounds must match the declared vector endianness.", check: Check::Syntax(part_select_reversed::part_select_reversed),
        },
        Rule { id: "SVL-COR-022", name: "NonBlockingInFunction", category: "Correctness", severity: Severity::Error, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: false, about: "Prohibits non-blocking assignments ('<=') to variables inside functions: the update lands after the caller has moved on. Interface and clocking block drives are exempt (IEEE 1800 § 13.4.4 allows non-blocking assignments in functions).", check: Check::Syntax(non_blocking_in_function::nonblocking_in_function),
        },
        Rule { id: "SVL-COR-025", name: "StreamingConcatenationSizeMismatch", category: "Correctness", severity: Severity::Info, profiles: ADVISORY, guidelines: &[], experimental: false, native: false, about: "Flags streaming concatenation operators ({<< { ... }} / {>> { ... }}) omitting an explicit slice size (IEEE 1800 § 11.4.14.2).", check: Check::Syntax(streaming_concatenation_size_mismatch::stream_slice),
        },
        Rule { id: "SVL-COR-026", name: "TimescalePrecisionMismatch", category: "Correctness", severity: Severity::Error, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: false, about: "Flags `timescale directives where the time precision is coarser than the time unit (IEEE 1800 § 3.14.2).", check: Check::Syntax(timescale_precision_mismatch::timescale_precision),
        },
        Rule { id: "SVL-COR-027", name: "MissingTimescaleInModule", category: "Correctness", severity: Severity::Warning, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: false, about: "Flags files and modules containing procedural delays (#) that lack an explicit `timescale or timeunit declaration.", check: Check::Syntax(missing_timescale_in_module::missing_timescale),
        },
        Rule { id: "RTL-CDC-001", name: "UnsynchronizedCdcCrossing", category: "RTL", severity: Severity::Warning, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: true, about: "Flags multi-bit buses and unsynchronized or combinationally gated signals driven in one clock domain and sampled directly in another clock domain.", check: Check::Syntax(unsynchronized_cdc_crossing::unsynchronized_cdc_crossing) },
        Rule { id: "SVL-COR-015", name: "MissingReturnPath", category: "Correctness", severity: Severity::Warning, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: true, about: "Flags non-void functions where a control-flow path reaches the end of the function without executing a return statement or assigning the function return variable.", check: Check::Syntax(missing_return_path::missing_return_path) },
        Rule { id: "SVL-COR-016", name: "UninitializedLocalRead", category: "Correctness", severity: Severity::Warning, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: true, about: "Flags automatic local scalar and handle variables in tasks and functions that are read before any write on all reaching paths.", check: Check::Syntax(uninitialized_local_read::uninitialized_local_read) },
        Rule { id: "SVL-COR-017", name: "UnwrittenOutputArgument", category: "Correctness", severity: Severity::Warning, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: true, about: "Flags output arguments of concrete non-virtual tasks and functions that are never assigned anywhere in the body.", check: Check::Syntax(unwritten_output_argument::unwritten_output_argument) },
        Rule { id: "RTL-FSM-002", name: "FsmUnreachableState", category: "RTL", severity: Severity::Warning, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: true, about: "Flags declared FSM enum states that are neither entered on reset nor targeted by any state transition.", check: Check::Syntax(fsm_unreachable_state::fsm_unreachable_state) },
        Rule { id: "RTL-FSM-003", name: "FsmDeadlockState", category: "RTL", severity: Severity::Warning, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: true, about: "Flags non-reset, non-terminal FSM enum states whose case arm has no outgoing transition to any other state.", check: Check::Syntax(fsm_deadlock_state::fsm_deadlock_state) },
        Rule { id: "RTL-SYN-001", name: "MixedResetPolarity", category: "RTL", severity: Severity::Warning, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: true, about: "Flags modules whose sequential blocks mix posedge and negedge sensitivity on the same reset signal.", check: Check::Syntax(mixed_reset_polarity::mixed_reset_polarity) },
        Rule { id: "RTL-SYN-002", name: "PartialResetInAlwaysFf", category: "RTL", severity: Severity::Warning, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: true, about: "Flags asynchronous-reset always_ff blocks that reset some assigned registers in the reset branch while leaving other registers in the same block unreset.", check: Check::Syntax(partial_reset_in_always_ff::partial_reset_in_always_ff) },
        Rule { id: "RTL-SYN-003", name: "CombinationalClockOrResetGate", category: "RTL", severity: Severity::Warning, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: true, about: "Flags always_ff blocks clocked by a locally driven combinational expression rather than a primary clock or integrated clock-gating cell.", check: Check::Syntax(combinational_clock_gate::combinational_clock_gate) },
        Rule { id: "RTL-SYN-004", name: "PortWidthMismatch", category: "RTL", severity: Severity::Warning, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: true, about: "Flags module and interface instance port connections whose elaborated packed bit-width differs from the formal port's bit-width.", check: Check::Syntax(port_width_mismatch::port_width_mismatch) },
        Rule { id: "RTL-SYN-005", name: "InferredLatchInComb", category: "RTL", severity: Severity::Warning, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: true, about: "Flags signals or bit-slices driven inside always_comb that are not assigned on every symbolic execution path, inferring unintended level-sensitive latches.", check: Check::Syntax(inferred_latch_in_comb::inferred_latch_in_comb) },
        Rule { id: "RTL-DAT-007", name: "FourStateToTwoStateAssign", category: "RTL", severity: Severity::Warning, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: true, about: "Flags synthesizable RTL assignments and module port connections that assign a 4-state signal or expression to a 2-state target (`bit`, `int`, `byte`, `shortint`, `longint`), silently converting unknown `X`/`Z` bits to `0`.", check: Check::Syntax(four_state_to_two_state_assign::four_state_to_two_state_assign) },
        Rule { id: "RTL-DAT-008", name: "CasezVariableItem", category: "RTL", severity: Severity::Warning, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: true, about: "Flags 'casez' statements with non-constant case-item expressions, where any 'z' bit in a dynamic case item acts as a don't-care wildcard and silently matches unintended branches (IEEE 1800 § 12.5.1).", check: Check::Syntax(casez_variable_item::casez_variable_item) },
        Rule { id: "RTL-DAT-009", name: "TwoStateRtlPort", category: "RTL", severity: Severity::Warning, profiles: SOUNDNESS, guidelines: &[], experimental: false, native: true, about: "Flags synthesizable RTL module ports declared with 2-state integral types (`bit`, `int`, `byte`, `shortint`, `longint`), which silently coerce unknown `X`/`Z` values to `0` at module boundaries.", check: Check::Syntax(two_state_rtl_port::two_state_rtl_port) },
    ]
}
