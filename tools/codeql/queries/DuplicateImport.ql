/**
 * @name Duplicate namespace import
 * @description A second import of the same namespace adds no names to the file scope.
 * @kind problem
 * @problem.severity recommendation
 * @precision very-high
 * @id jvav/duplicate-import
 * @tags maintainability
 */

import jvav

from NamespaceImport directive
where
  exists(NamespaceImport earlier |
    earlier.getFile() = directive.getFile() and
    earlier.getNamespaceName() = directive.getNamespaceName() and
    (
      earlier.getLocation().getStartLine() < directive.getLocation().getStartLine()
      or
      earlier.getLocation().getStartLine() = directive.getLocation().getStartLine() and
      earlier.getLocation().getStartColumn() < directive.getLocation().getStartColumn()
    )
  )
select directive, "Remove this repeated import of " + directive.getNamespaceName() + "."
