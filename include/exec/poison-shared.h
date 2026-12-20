#ifndef AEMU_POISON_SHARED_H
#define AEMU_POISON_SHARED_H

#include "poison-target.h"

/* These objects also link across execution modes. */
#pragma GCC poison CONFIG_USER_ONLY CONFIG_DIFF CONFIG_PLUGIN

#endif
