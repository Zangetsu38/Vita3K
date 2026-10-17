// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#include "SceModulemgr.h"
#include <cpu/state.h>
#include <io/functions.h>
#include <kernel/load_self.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <mem/functions.h>

#include "../SceAppMgr/SceAppMgr.h"
#include <appmgr/functions.h>
#include <modules/module_parent.h>
#include <modules/system_version.h>
#include <util/lock_and_find.h>

#include <cstring>
#include <limits>
#include <string_view>

#include <util/tracy.h>
TRACY_MODULE_NAME(SceModulemgr);

EXPORT(int, _sceKernelCloseModule) {
    TRACY_FUNC(_sceKernelCloseModule);
    return UNIMPLEMENTED();
}

EXPORT(SceUID, _sceKernelLoadModule, char *path, int flags, SceKernelLMOption *option) {
    TRACY_FUNC(_sceKernelLoadModule, path, flags, option);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (!path)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    MemState &mem = caller->cpu->mem;
    if (emuenv.kernel.is_primary_address_space(mem)) {
        if (const SceInt32 error = emuenv.kernel.check_primary_module_loader(thread_id))
            return RET_ERROR(error);
        return load_module(emuenv, path);
    }

    IOState *io = find_process_io(emuenv, mem);
    if (!io) {
        LOG_ERROR("Cannot load module '{}' without process IO state", path);
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }
    return load_module(emuenv, mem, *io, path);
}

static int write_status(MemState &mem, Ptr<SceInt32> out, SceInt32 status, int result) {
    const char *export_name = __FUNCTION__;
    if (!out)
        return result;
    if (!is_valid_addr_len(mem, out.address(), sizeof(SceInt32)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    *out.get(mem) = status;
    return result;
}

static bool is_unreadable(const MemState &mem, Ptr<const void> option, SceSize size) {
    return option && !is_valid_addr_len(mem, option.address(), size);
}

static SceUID kernel_start_module(EmuEnvState &emuenv, MemState &mem, SceUID module_id, SceSize args, Ptr<const void> argp, int *pRes) {
    const char *export_name = __FUNCTION__;
    const SceKernelModulePtr module = lock_and_find(module_id, emuenv.kernel.loaded_modules, emuenv.kernel.mutex);
    if (!module || module->address_space != &mem)
        return RET_ERROR(SCE_KERNEL_ERROR_MODULEMGR_NO_MOD);
    const ModuleStatus result = start_module(emuenv, *module, args, argp);
    if (!result)
        return result.error();
    if (pRes)
        *pRes = static_cast<int>(*result);
    return SCE_KERNEL_OK;
}

static int kernel_stop_module(EmuEnvState &emuenv, MemState &mem, SceUID module_id, SceSize args, Ptr<const void> argp, int *pRes) {
    const char *export_name = __FUNCTION__;
    const SceKernelModulePtr module = lock_and_find(module_id, emuenv.kernel.loaded_modules, emuenv.kernel.mutex);
    if (!module || module->address_space != &mem)
        return RET_ERROR(SCE_KERNEL_ERROR_MODULEMGR_NO_MOD);
    const ModuleStatus result = stop_module(emuenv, *module, args, argp);
    if (!result)
        return result.error();
    if (pRes)
        *pRes = static_cast<int>(*result);
    return SCE_KERNEL_OK;
}

static bool module_loader_allowed(EmuEnvState &emuenv, const ThreadStatePtr &caller, MemState &mem, int &error) {
    if (emuenv.kernel.is_primary_address_space(mem)) {
        error = emuenv.kernel.check_primary_module_loader(caller->id);
        return error == SCE_KERNEL_OK;
    }
    return true;
}

EXPORT(SceUID, _sceKernelLoadStartModule, const char *path, SceSize args, Ptr<const void> argp, Ptr<const SceKernelModuleCall_opt> opt) {
    TRACY_FUNC(_sceKernelLoadStartModule, path, args, argp, opt);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    if (!path)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    int error = SCE_KERNEL_OK;
    if (!module_loader_allowed(emuenv, caller, mem, error))
        return RET_ERROR(error);
    if (!is_valid_addr_len(mem, opt.address(), sizeof(SceKernelModuleCall_opt)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const SceKernelModuleCall_opt block = *opt.get(mem);
    if (is_unreadable(mem, block.option, sizeof(SceSize)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceInt32 status = 0;
    SceUID result = RET_ERROR(SCE_KERNEL_ERROR_INVALID_FLAGS);
    if (!(block.flags & ~0x10)) {
        IOState *io = nullptr;
        const bool primary = emuenv.kernel.is_primary_address_space(mem);
        if (!primary)
            io = find_process_io(emuenv, mem);
        if (primary || io) {
            const SceUID module_id = primary ? load_module(emuenv, path) : load_module(emuenv, mem, *io, path);
            if (module_id < 0) {
                result = module_id;
            } else if (const int start_error = kernel_start_module(emuenv, mem, module_id, args, argp, reinterpret_cast<int *>(&status)); start_error < 0) {
                const int unload_error = unload_module(emuenv, mem, module_id);
                result = unload_error < 0 ? unload_error : start_error;
            } else {
                result = module_id;
            }
        } else {
            LOG_ERROR("Cannot load module '{}' without process IO state", path);
            result = RET_ERROR(SCE_KERNEL_ERROR_ERROR);
        }
    }
    return write_status(mem, block.status, status, result);
}

EXPORT(SceUID, _sceKernelOpenModule, const char *moduleFileName, SceSize args, Ptr<const void> argp, SceUInt32 flags, const SceKernelLMOption *pOpt, int *pRes) {
    TRACY_FUNC(_sceKernelOpenModule, moduleFileName, args, argp, flags, pOpt, pRes);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    int error = SCE_KERNEL_OK;
    if (!module_loader_allowed(emuenv, caller, mem, error))
        return RET_ERROR(error);
    if (!moduleFileName)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (std::string_view(moduleFileName).contains("rgpluginsgm_psvita")) {
        LOG_WARN("Bypass load this module: {}", moduleFileName);
        return SCE_KERNEL_ERROR_MODULEMGR_INVALID_TYPE;
    }
    const bool primary = emuenv.kernel.is_primary_address_space(mem);
    IOState *io = primary ? nullptr : find_process_io(emuenv, mem);
    if (!primary && !io)
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    const SceUID module_id = primary ? load_module(emuenv, moduleFileName) : load_module(emuenv, mem, *io, moduleFileName);
    if (module_id < 0)
        return module_id;
    const int start_result = kernel_start_module(emuenv, mem, module_id, args, argp, pRes);
    if (start_result < 0) {
        const int unload_error = unload_module(emuenv, mem, module_id);
        return unload_error < 0 ? unload_error : start_result;
    }
    return module_id;
}

EXPORT(int, _sceKernelStartModule, SceUID uid, SceSize args, Ptr<const void> argp, Ptr<const SceKernelModuleCall_opt> opt) {
    TRACY_FUNC(_sceKernelStartModule, uid, args, argp, opt);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    int error = SCE_KERNEL_OK;
    if (!module_loader_allowed(emuenv, caller, mem, error))
        return RET_ERROR(error);
    if (!is_valid_addr_len(mem, opt.address(), sizeof(SceKernelModuleCall_opt)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const SceKernelModuleCall_opt block = *opt.get(mem);
    if (is_unreadable(mem, block.option, sizeof(SceKernelStartModuleOpt)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceInt32 status = 0;
    const int result = !block.status ? RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT) : block.flags ? RET_ERROR(SCE_KERNEL_ERROR_INVALID_FLAGS)
                                                                                                  : kernel_start_module(emuenv, mem, uid, args, argp, reinterpret_cast<int *>(&status));
    return write_status(mem, block.status, status, result);
}

EXPORT(int, _sceKernelStopModule, SceUID uid, SceSize args, Ptr<const void> argp, Ptr<const SceKernelModuleCall_opt> opt) {
    TRACY_FUNC(_sceKernelStopModule, uid, args, argp, opt);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    int error = SCE_KERNEL_OK;
    if (!module_loader_allowed(emuenv, caller, mem, error))
        return RET_ERROR(error);
    if (!is_valid_addr_len(mem, opt.address(), sizeof(SceKernelModuleCall_opt)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const SceKernelModuleCall_opt block = *opt.get(mem);
    if (is_unreadable(mem, block.option, sizeof(SceKernelStopModuleOpt)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    SceInt32 status = 0;
    const int result = !block.status ? RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT) : block.flags ? RET_ERROR(SCE_KERNEL_ERROR_INVALID_FLAGS)
                                                                                                  : kernel_stop_module(emuenv, mem, uid, args, argp, reinterpret_cast<int *>(&status));
    return write_status(mem, block.status, status, result);
}

EXPORT(int, _sceKernelStopUnloadModule, SceUID uid, SceSize args, Ptr<const void> argp, Ptr<const SceKernelModuleCall_opt> opt) {
    TRACY_FUNC(_sceKernelStopUnloadModule, uid, args, argp, opt);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    int error = SCE_KERNEL_OK;
    if (!module_loader_allowed(emuenv, caller, mem, error))
        return RET_ERROR(error);
    if (!is_valid_addr_len(mem, opt.address(), sizeof(SceKernelModuleCall_opt)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const SceKernelModuleCall_opt block = *opt.get(mem);
    if (is_unreadable(mem, block.option, sizeof(SceKernelULMOption)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (block.option && Ptr<const SceKernelULMOption>(block.option.address()).get(mem)->size != sizeof(SceKernelULMOption))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT);
    SceInt32 status = 0;
    int result = RET_ERROR(SCE_KERNEL_ERROR_INVALID_FLAGS);
    if (!block.flags) {
        result = kernel_stop_module(emuenv, mem, uid, args, argp, reinterpret_cast<int *>(&status));
        if (result >= 0)
            result = unload_module(emuenv, mem, uid);
    }
    return write_status(mem, block.status, status, result);
}

EXPORT(int, _sceKernelUnloadModule, SceUID uid, SceUInt32 flags, const void *pOpt) {
    TRACY_FUNC(_sceKernelUnloadModule);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    MemState &mem = caller->cpu->mem;
    if (emuenv.kernel.is_primary_address_space(mem)) {
        if (const SceInt32 error = emuenv.kernel.check_primary_module_loader(thread_id))
            return RET_ERROR(error);
    }
    return unload_module(emuenv, mem, uid);
}

EXPORT(int, sceKernelGetAllowedSdkVersionOnSystem) {
    TRACY_FUNC(sceKernelGetAllowedSdkVersionOnSystem);
    return static_cast<int>(EMULATED_SYSTEM_VERSION);
}

EXPORT(int, sceKernelGetLibraryInfoByNID) {
    TRACY_FUNC(sceKernelGetLibraryInfoByNID);
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelGetModuleIdByAddr, Ptr<void> addr) {
    TRACY_FUNC(sceKernelGetModuleIdByAddr, addr);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);

    for (const auto &module : emuenv.kernel.loaded_modules) {
        if (module.second->address_space != &caller->cpu->mem)
            continue;
        for (auto &segment : module.second->info.segments) {
            const auto segment_address_begin = segment.vaddr.address();
            const auto segment_address_end = segment_address_begin + segment.memsz;
            if (addr.address() > segment_address_begin && addr.address() < segment_address_end) {
                return module.first;
            }
        }
    }

    return RET_ERROR(SCE_KERNEL_ERROR_MODULEMGR_NOENT);
}

EXPORT(int, sceKernelGetModuleInfo, SceUID modid, SceKernelModuleInfo *info) {
    TRACY_FUNC(sceKernelGetModuleInfo, modid, info);
    if (!info)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const SceKernelModulePtr module = lock_and_find(modid, emuenv.kernel.loaded_modules, emuenv.kernel.mutex);
    if (!module || module->address_space != &caller->cpu->mem) {
        return RET_ERROR(SCE_KERNEL_ERROR_LIBRARYDB_NO_MOD);
    }

    memcpy(info, &module->info, module->info.size);

    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelGetModuleList, int flags, SceUID *modids, int *num) {
    TRACY_FUNC(sceKernelGetModuleList, flags, modids, num);
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const std::lock_guard<std::mutex> lock(emuenv.kernel.mutex);
    // for Maidump main module should be the last module
    int i = 0;
    SceUID main_module_id = 0;
    for (auto &[module_id, module] : emuenv.kernel.loaded_modules) {
        if (module->address_space != &caller->cpu->mem)
            continue;
        if (module->info.path == "app0:" + emuenv.self_path) {
            main_module_id = module_id;
        } else {
            modids[i] = module_id;
            i++;
        }
    }
    if (main_module_id != 0) {
        modids[i] = main_module_id;
        i++;
    }
    *num = i;
    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelGetSystemSwVersion, Ptr<SceKernelSystemSwVersion> info) {
    TRACY_FUNC(sceKernelGetSystemSwVersion, info.address());
    const ThreadStatePtr caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    if (!info || info.address() > std::numeric_limits<Address>::max() - (sizeof(SceKernelSystemSwVersion) - 1))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    SceKernelSystemSwVersion result{};
    if (!read_guest_memory(mem, info.address(), &result.size, sizeof(result.size)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    if (result.size != sizeof(result))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_ARGUMENT_SIZE);

    // Vita3K exposes a compatibility version; it does not track the installed firmware version.
    LOG_WARN_ONCE("Reporting compatibility firmware version 3.74; installed firmware version is not tracked");
    std::memcpy(result.version_string, EMULATED_SYSTEM_VERSION_STRING, sizeof(EMULATED_SYSTEM_VERSION_STRING));
    result.version = EMULATED_SYSTEM_VERSION;
    if (!write_guest_memory(mem, info.address(), &result, sizeof(result)))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);

    return SCE_KERNEL_OK;
}

EXPORT(int, sceKernelInhibitLoadingModule) {
    TRACY_FUNC(sceKernelInhibitLoadingModule);
    return UNIMPLEMENTED();
}

EXPORT(int, sceKernelIsCalledFromSysModule) {
    TRACY_FUNC(sceKernelIsCalledFromSysModule);
    return UNIMPLEMENTED();
}
