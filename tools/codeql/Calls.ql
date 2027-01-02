/**
 * @name Statically resolved Jvav calls
 * @description Lists calls with a source location and the function chosen by Mamba.
 * @kind table
 * @id jvav/resolved-calls
 */

import jvav

from Call site, Function target, Location loc
where target = site.getTarget() and loc = site.getLocation()
select loc.getFile().getAbsolutePath() as file, loc.getStartLine() as line,
  loc.getStartColumn() as col, target.getModule() as targetModule, target as callee
