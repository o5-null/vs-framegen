#pragma once
// Device setup and resource lifetime for NgxVkRunner. Included by ngx_vk_runner.h inside
// namespace vdlssg after the class declaration; the implementation is split by responsibility
// into ngx_vk_runner_init.h (instance/device setup) and ngx_vk_runner_resources.h (images,
// buffers, persistent staging maps and teardown).

#include "engines/ngx/mfg/ngx_vk_runner_init.h"
#include "engines/ngx/mfg/ngx_vk_runner_resources.h"
