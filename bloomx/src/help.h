#ifndef HELP_H
#define HELP_H
#include "value.h"

/* Print help for a topic string or a function value.
   If v is VAL_FUNC, show the function's signature.
   If v is VAL_STR,  show the named topic.
   If v is VAL_NONE (no argument), show the overview. */
void bx_help(BloomValue v);

#endif /* HELP_H */
