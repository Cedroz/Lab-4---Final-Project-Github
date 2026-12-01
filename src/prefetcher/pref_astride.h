#ifndef __PREF_ASTRIDE_H__
#define __PREF_ASTRIDE_H__
#include "pref_common.h"
void pref_astride_init(HWP* hwp);
void pref_astride_dl0_miss(Addr lineAddr, Addr loadPC);
void pref_astride_dl0_hit(Addr lineAddr, Addr loadPC);
void pref_astride_dl0_pref_hit(Addr lineAddr, Addr loadPC);
#endif
