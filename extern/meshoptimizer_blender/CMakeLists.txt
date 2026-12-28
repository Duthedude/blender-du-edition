# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

set(INC
  PUBLIC ../meshoptimizer/src
  PUBLIC ../meshoptimizer/demo
)

set(INC_SYS
)

set(SRC
  ../meshoptimizer/src/allocator.cpp
  ../meshoptimizer/src/clusterizer.cpp
  ../meshoptimizer/src/indexanalyzer.cpp
  ../meshoptimizer/src/indexcodec.cpp
  ../meshoptimizer/src/indexgenerator.cpp
  ../meshoptimizer/src/meshletcodec.cpp
  ../meshoptimizer/src/meshletutils.cpp
  ../meshoptimizer/src/opacitymap.cpp
  ../meshoptimizer/src/overdrawoptimizer.cpp
  ../meshoptimizer/src/partition.cpp
  ../meshoptimizer/src/quantization.cpp
  ../meshoptimizer/src/rasterizer.cpp
  ../meshoptimizer/src/remesher.cpp
  ../meshoptimizer/src/simplifier.cpp
  ../meshoptimizer/src/spatialorder.cpp
  ../meshoptimizer/src/stripifier.cpp
  ../meshoptimizer/src/tangentspace.cpp
  ../meshoptimizer/src/vcacheoptimizer.cpp
  ../meshoptimizer/src/vertexcodec.cpp
  ../meshoptimizer/src/vertexfilter.cpp
  ../meshoptimizer/src/vfetchoptimizer.cpp
  ../meshoptimizer/src/meshoptimizer.h
  ../meshoptimizer/demo/clusterlod.h
)

set(LIB
)

blender_add_lib(extern_meshoptimizer "${SRC}" "${INC}" "${INC_SYS}" "${LIB}")
add_library(bf::extern::meshoptimizer ALIAS extern_meshoptimizer)
