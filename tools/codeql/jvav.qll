/** Jvav syntax, bindings and control flow from the Mamba front end. */

class File extends @file {
  string getAbsolutePath() { files(this, result) }

  /** Holds if transition lowering changed the file's source offsets. */
  predicate isExpanded() { jvav_expanded(this) }

  string toString() { result = this.getAbsolutePath() }
}

class Location extends @location_default {
  File getFile() { locations_default(this, result, _, _, _, _) }

  /** Both endpoints are inclusive. Columns count UTF-8 bytes starting at one. */
  predicate hasLocationInfo(string path, int sl, int sc, int el, int ec) {
    exists(File f | locations_default(this, f, sl, sc, el, ec) and path = f.getAbsolutePath())
  }

  int getStartLine() { locations_default(this, _, result, _, _, _) }

  int getStartColumn() { locations_default(this, _, _, result, _, _) }

  int getEndLine() { locations_default(this, _, _, _, result, _) }

  int getEndColumn() { locations_default(this, _, _, _, _, result) }

  string toString() {
    result = this.getFile().getAbsolutePath() + ":" + this.getStartLine().toString() + ":" +
      this.getStartColumn().toString()
  }
}

class Type extends @jvav_type {
  string getName() { jvav_types(this, result) }

  string toString() { result = this.getName() }
}

/** A bound syntax node. Generated subtrees can have shared children. */
class Node extends @jvav_node {
  File getFile() { jvav_nodes(this, result, _) }

  string getKind() { jvav_nodes(this, _, result) }

  Location getLocation() { jvav_locations(this, result) }

  /** Gets a child by zero-based traversal index. */
  Node getChild(int i) { jvav_children(this, i, result) }

  Node getParent() { jvav_children(result, _, this) }

  /** Holds for nodes appended after parsing, including instantiated bodies. */
  predicate isGenerated() { jvav_generated(this) }

  predicate isInUnsafeContext() { jvav_unsafe(this) }

  string getName() { jvav_names(this, result) }

  string getLiteralText() { jvav_literals(this, result) }

  string getOperatorText() { jvav_operators(this, result) }

  Type getType() { jvav_type_of(this, result) }

  Symbol getBinding() {
    jvav_bindings(this, result) or
    jvav_constants(this, result) or
    jvav_addresses(this, result)
  }

  BasicBlock getEntryBlock() { jvav_entries(this, result) }

  string toString() { result = this.getKind() }
}

/** A namespace import, excluding foreign header directives. */
class NamespaceImport extends Node {
  NamespaceImport() { jvav_namespace_imports(this, _) }

  /** Gets the path normalized by the binder. */
  string getNamespaceName() { jvav_namespace_imports(this, result) }
}

/** A function, parameter or variable. Symbol identity is local to a compilation. */
class Symbol extends @jvav_symbol {
  string getKind() { jvav_symbols(this, result, _, _) }

  string getName() { jvav_symbols(this, _, result, _) }

  string getModule() { jvav_symbols(this, _, _, result) }

  /** Gets the name location when the declaration has a source file. */
  Location getLocation() { jvav_locations(this, result) }

  Node getDeclaration() { jvav_declarations(this, result) }

  /** Gets the return type for a function, or the value type otherwise. */
  Type getType() { jvav_type_of(this, result) }

  string toString() { result = this.getName() }
}

class Function extends Symbol {
  Function() { this.getKind() = "function" }

  /** Gets a parameter by zero-based slot, including any implicit receiver. */
  Symbol getParameter(int i) { jvav_parameters(this, i, result) }
}

class Call extends Node {
  Call() { this.getKind() = "call_expression" }

  /** Gets the statically selected overload, if one exists. */
  Function getTarget() { jvav_call_targets(this, result) }

  predicate isIndirect() { jvav_indirect_calls(this) }

  /** Gets the argument in Mamba's zero-based bound operand list. */
  Node getArgument(int slot) { jvav_arguments(this, slot, _, result, _) }

  /** Gets the argument evaluated at zero-based step i, including defaults. */
  Node getArgumentInEvaluationOrder(int i) { jvav_arguments(this, _, i, result, _) }

  predicate usesDefault(int slot) { jvav_arguments(this, slot, _, _, 1) }
}

class BasicBlock extends @jvav_block {
  Node getOwner() { jvav_blocks(this, result, _, _) }

  int getIndex() { jvav_blocks(this, _, result, _) }

  predicate isReachable() { jvav_blocks(this, _, _, 1) }

  Node getOperation(int i) { jvav_operations(this, i, result) }

  /** Gets the condition, return statement or thrown expression at the block end. */
  Node getTerminator(string kind) { jvav_terminators(this, kind, result) }

  BasicBlock getSuccessor() { jvav_edges(this, result, _) }

  /** Edge kinds are jump, true, false, handler and exit. */
  BasicBlock getSuccessor(string kind) { jvav_edges(this, result, kind) }

  string toString() { result = "block " + this.getIndex().toString() }
}
