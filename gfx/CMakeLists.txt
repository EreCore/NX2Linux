# SPDX-License-Identifier: GPL-2.0-or-later
# Graphical mode: vfb display, uinput input, starting graphical programs.
if(NX2_TARGET STREQUAL "sim" OR NX2_TARGET STREQUAL "switch2")
  add_library(nx2gfx STATIC display.c input.c)
  target_include_directories(nx2gfx PUBLIC .)
  target_link_libraries(nx2gfx PUBLIC nx2rt nx2kernel nx2diag)
endif()
if(NX2_TARGET STREQUAL "sim")
  add_executable(nx2fb tests/nx2fb.c)
  target_link_libraries(nx2fb nx2gfx nx2session)
endif()
