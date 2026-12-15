// raster_pool.h - a few helper threads that fill big triangles in parallel.
#pragma once
#include <functional>
int  raster_pool_size();                                   // helper threads (0 = none)
void raster_parallel(int jobs, const std::function<void(int)>& fn);   // runs fn(0..jobs-1), returns when all are done
