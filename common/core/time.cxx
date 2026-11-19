/* Copyright (C) 2002-2005 RealVNC Ltd.  All Rights Reserved.
 * Copyright 2011-2019 Pierre Ossman for Cendio AB
 * 
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 * 
 * This software is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 * 
 * You should have received a copy of the GNU General Public License
 * along with this software; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307,
 * USA.
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <time.h>

#include <core/time.h>

static_assert(sizeof(time_t) >= 8, "TigerVNC requires 64-bit time_t");

namespace core {

  unsigned msBetween(Clock::time_point first, Clock::time_point second)
  {
    if (second <= first)
      return 0;

    auto elapsed = second - first;
    auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed);
    if (millis < elapsed)
      ++millis;
    return millis.count() > UINT_MAX ? UINT_MAX : millis.count();
  }

  unsigned msSince(Clock::time_point then)
  {
    return msBetween(then, Clock::now());
  }

  unsigned msUntil(Clock::time_point then)
  {
    return msBetween(Clock::now(), then);
  }

}
