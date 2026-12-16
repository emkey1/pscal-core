#include <stdbool.h>
#include "core/globals.h"

PSCAL_THREAD_LOCAL int gParamCount = 0;
PSCAL_THREAD_LOCAL char **gParamValues = NULL;
PSCAL_THREAD_LOCAL bool gParamValuesOwned = false;
/* What ParamStr(0) gives: the running program's path (a front end sets it
 * to its source file's absolute path), or "" when none was set. */
PSCAL_THREAD_LOCAL const char *gProgramPath = NULL;
