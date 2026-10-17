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

#include "SceIofilemgr.h"

#include <../SceAppMgr/SceAppMgr.h>
#include <appmgr/functions.h>
#include <cpu/state.h>
#include <io/device.h>
#include <io/functions.h>
#include <kernel/state.h>
#include <kernel/thread/lightweight.h>
#include <kernel/thread/thread_state.h>
#include <kernel/types.h>
#include <mem/functions.h>
#include <module/guest_printf.h>
#include <modules/module_parent.h>

#include <io/io.h>

#include <array>
#include <map>
#include <mutex>
#include <string>

#include <util/tracy.h>
TRACY_MODULE_NAME(SceIofilemgr);

namespace {

constexpr int IO_FLOCK_UNLOCK = 0x110;
constexpr int IO_FLOCK_SHARED = 0x101;
constexpr int IO_FLOCK_EXCLUSIVE = 0x102;
constexpr int IO_FLOCK_RESERVED = 0x104;

using FileLockOwner = std::pair<SceUID, SceUID>;
using FileLockOwners = std::map<FileLockOwner, int>;

std::mutex file_flocks_mutex;
std::map<std::string, FileLockOwners> file_flocks;

void release_file_flock(SceUID process_id, SceUID fd) {
    const std::lock_guard lock(file_flocks_mutex);
    const FileLockOwner owner{ process_id, fd };
    for (auto file = file_flocks.begin(); file != file_flocks.end();) {
        file->second.erase(owner);
        if (file->second.empty())
            file = file_flocks.erase(file);
        else
            ++file;
    }
}

} // namespace

int chstat(EmuEnvState &emuenv, SceUID thread_id, const char *export_name, Ptr<const char> path, Ptr<const SceIoStat> stat, int bits) {
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return change_stat_guest(*context->io, context->thread->cpu->mem, path, stat, bits, emuenv.vita_fs_path, export_name);
}

int chstat_by_fd(EmuEnvState &emuenv, SceUID thread_id, const char *export_name, SceUID fd, Ptr<const SceIoStat> stat, int bits) {
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return change_stat_by_fd_guest(*context->io, context->thread->cpu->mem, fd, stat, bits, export_name);
}

EXPORT(int, _sceIoChstat, Ptr<const char> path, Ptr<const SceIoStat> stat, const int bits, Ptr<const void> opt) {
    TRACY_FUNC(_sceIoChstat, path, stat, bits, opt);
    return chstat(emuenv, thread_id, export_name, path, stat, bits);
}

EXPORT(int, _sceIoChstatAsync) {
    TRACY_FUNC(_sceIoChstatAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoChstatByFd, const SceUID fd, Ptr<const SceIoStat> stat, const int bits) {
    TRACY_FUNC(_sceIoChstatByFd, fd, stat, bits);
    return chstat_by_fd(emuenv, thread_id, export_name, fd, stat, bits);
}

EXPORT(int, _sceIoCompleteMultiple) {
    TRACY_FUNC(_sceIoCompleteMultiple);
    return UNIMPLEMENTED();
}

int devctl(EmuEnvState &emuenv, SceUID thread_id, const char *export_name, Ptr<const char> dev, SceInt cmd, Ptr<const void> indata, SceSize inlen, Ptr<void> outdata, SceSize outlen) {
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    auto &mem = context->thread->cpu->mem;
    // The device name is copied with a limit of 0x400 bytes
    std::string device_name;
    if (dev) {
        const auto error = module::read_guest_printf_string(mem, dev.address(), 0x400, false, device_name);
        if (error == module::GuestPrintfError::limit)
            return RET_ERROR(SCE_KERNEL_ERROR_NO_MEMORY);
        if (error != module::GuestPrintfError::none)
            return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    }
    // Commands with these bits are for system programs
    if (cmd & 0xE00)
        return RET_ERROR(SCE_ERROR_ERRNO_EUNSUP);
    if (indata && !is_valid_addr_len(mem, indata.address(), inlen))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    if (!dev)
        return RET_ERROR(SCE_ERROR_ERRNO_EFAULT);
    // Only the root of a device takes commands
    const VitaIoDevice device = device::get_device(device_name.c_str());
    if (device == VitaIoDevice::_INVALID || !device::remove_device_from_path(device_name.c_str(), device).empty())
        return RET_ERROR(SCE_ERROR_ERRNO_ENODEV);
    switch (cmd) {
    case SCE_IO_DEVCTL_GET_FREE_SPACE: {
        // The short answer ends before the volume fields
        if (outlen != offsetof(SceIoDevInfo, serial) && outlen != sizeof(SceIoDevInfo))
            return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);

        // A device with no host directory has no volume to report on
        std::error_code error;
        const fs::space_info space = fs::space(emuenv.vita_fs_path / device::get_device_string(device, false), error);
        if (error)
            return RET_ERROR(SCE_ERROR_ERRNO_ENODEV);
        // The devices are host directories with no cluster size, so the answer uses a fixed one that
        // the sizes are rounded to
        constexpr SceSize cluster_size = 4096;
        // The answer is built in a buffer filled with 0xFF, which is copied whole
        SceIoDevInfo info;
        std::memset(&info, 0xFF, sizeof(info));
        info.max_size = space.capacity / cluster_size * cluster_size;
        info.free_size = space.available / cluster_size * cluster_size;
        info.cluster_size = cluster_size;
        if (outlen == sizeof(SceIoDevInfo)) {
            info.unused = 0;
            info.serial = 0;
            std::ranges::fill(info.label, ' ');
            info.end = 0;
        }
        if (outdata) {
            if (!write_guest_memory(mem, outdata.address(), &info, outlen))
                return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
        }
        return 0;
    }
    default:
        // The free space query is the only command a game can use
        LOG_WARN("{}: devctl command {:#x} on {} refused", export_name, cmd, device_name);
        return RET_ERROR(SCE_ERROR_ERRNO_EUNSUP);
    }
}

// The ioctl reads its input and output from the guest after the descriptor and command checks
int ioctl(IOState &io, MemState &mem, const char *export_name, SceUID fd, int cmd, Ptr<const void> indata, SceSize inlen, Ptr<void> outdata, SceSize outlen) {
    if (const int error = ioctl_check(io, fd, cmd, export_name); error < 0)
        return error;
    if ((indata && !is_valid_addr_len(mem, indata.address(), inlen)) || (outdata && !is_valid_addr_len(mem, outdata.address(), outlen)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    // The buffer cache settings take 0x1C bytes, an input or output shorter than that and not mapped counts as none
    const void *const in = is_valid_addr_len(mem, indata.address(), 0x1C) ? indata.get(mem) : nullptr;
    void *const out = is_valid_addr_len(mem, outdata.address(), 0x1C) ? outdata.get(mem) : nullptr;
    return ioctl_file(io, fd, cmd, in, out, outlen, export_name);
}

int dread(EmuEnvState &emuenv, const char *export_name, SceUID fd, Ptr<SceIoDirent> dir) {
    if (!dir)
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    // The whole entry is read in before the descriptor is looked up
    SceIoDirent *const host_dir = mapped_buffer(emuenv.mem, dir, sizeof(SceIoDirent));
    if (!host_dir)
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    return read_dir(emuenv.io, fd, host_dir, emuenv.vita_fs_path, export_name);
}

EXPORT(int, _sceIoDevctl, Ptr<const char> dev, SceInt cmd, Ptr<const void> indata, Ptr<const _sceIoControlOpt> opt) {
    TRACY_FUNC(_sceIoDevctl, dev, cmd, indata, opt);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    std::array<uint8_t, 0x18> block_bytes{};
    if (!opt || !read_guest_memory(context->thread->cpu->mem, opt.address(), block_bytes.data(), block_bytes.size()))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    _sceIoControlOpt block{};
    std::memcpy(&block, block_bytes.data(), sizeof(block));
    return devctl(emuenv, thread_id, export_name, dev, cmd, indata, block.inlen, block.outdata, block.outlen);
}

EXPORT(int, _sceIoDevctlAsync) {
    TRACY_FUNC(_sceIoDevctlAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoDopen, Ptr<const char> dir) {
    TRACY_FUNC(_sceIoDopen, dir);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return open_dir_guest(*context->io, context->thread->cpu->mem, dir, emuenv.vita_fs_path, export_name);
}

EXPORT(int, _sceIoDread, const SceUID fd, Ptr<SceIoDirent> dir) {
    TRACY_FUNC(_sceIoDread, fd, dir);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return read_dir_guest(*context->io, context->thread->cpu->mem, fd, dir, emuenv.vita_fs_path, export_name);
}

EXPORT(int, _sceIoGetstat, Ptr<const char> file, Ptr<SceIoStat> stat) {
    TRACY_FUNC(_sceIoGetstat, file, stat);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return stat_file_guest(*context->io, context->thread->cpu->mem, file, stat, emuenv.vita_fs_path, export_name);
}

EXPORT(int, _sceIoGetstatAsync) {
    TRACY_FUNC(_sceIoGetstatAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoGetstatByFd, const SceUID fd, Ptr<SceIoStat> stat) {
    TRACY_FUNC(_sceIoGetstatByFd, fd, stat);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return stat_file_by_fd_guest(*context->io, context->thread->cpu->mem, fd, stat, emuenv.vita_fs_path, export_name);
}

EXPORT(int, _sceIoIoctl, SceUID fd, int cmd, Ptr<const void> argp, Ptr<const _sceIoControlOpt> opt) {
    TRACY_FUNC(_sceIoIoctl, fd, cmd, argp, opt);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    std::array<uint8_t, 0x10> block_bytes{};
    auto &mem = context->thread->cpu->mem;
    if (!opt || !read_guest_memory(mem, opt.address(), block_bytes.data(), block_bytes.size()))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    _sceIoControlOpt block{};
    std::memcpy(&block, block_bytes.data(), sizeof(block));
    return ioctl(*context->io, mem, export_name, fd, cmd, argp, block.inlen, block.outdata, block.outlen);
}

EXPORT(int, _sceIoIoctlAsync) {
    TRACY_FUNC(_sceIoIoctlAsync);
    return UNIMPLEMENTED();
}

EXPORT(SceOff, _sceIoLseek, const SceUID fd, Ptr<_sceIoLseekOpt> opt) {
    TRACY_FUNC(_sceIoLseek, fd, opt);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    _sceIoLseekOpt options{};
    if (!opt || !threadmgr::copy_sync_guest_bytes(context->thread->cpu->mem, opt.address(), &options, sizeof(options), false))
        return RET_ERROR(SCE_KERNEL_ERROR_ILLEGAL_ADDR);
    return seek_file(fd, options.offset, options.whence, *context->io, export_name);
}

EXPORT(int, _sceIoLseekAsync) {
    TRACY_FUNC(_sceIoLseekAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoMkdir, Ptr<const char> dir, const SceMode mode) {
    TRACY_FUNC(_sceIoMkdir, dir, mode);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return create_dir_guest(*context->io, context->thread->cpu->mem, dir, mode, emuenv.vita_fs_path, export_name);
}

EXPORT(int, _sceIoMkdirAsync) {
    TRACY_FUNC(_sceIoMkdirAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoOpen, Ptr<const char> file, const int flags, const SceMode mode) {
    TRACY_FUNC(_sceIoOpen, file, flags, mode);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return open_file_guest(*context->io, context->thread->cpu->mem, file, flags, mode, emuenv.vita_fs_path, export_name);
}

EXPORT(SceUID, _sceIoOpenAsync, Ptr<const char> file, const int flags, const SceMode mode, Ptr<uint8_t> result) {
    TRACY_FUNC(_sceIoOpenAsync, file, flags, mode, result.address());
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return open_file_async(*context->io, emuenv.kernel, context->thread->cpu->mem, thread_id, file, flags, mode, result, emuenv.vita_fs_path, export_name);
}

EXPORT(SceSSize, _sceIoPread, SceUID fd, Ptr<void> buf, SceSize size, Ptr<const _sceIoOffsetOpt> offset) {
    TRACY_FUNC(_sceIoPread, fd, buf, size, offset);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    std::array<SceUInt32, 4> block{};
    if (!offset || !read_guest_memory(context->thread->cpu->mem, offset.address(), block.data(), sizeof(block)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const SceOff position = static_cast<SceOff>((static_cast<uint64_t>(block[1]) << 32) | block[0]);
    return pread_file_guest(*context->io, context->thread->cpu->mem, fd, buf.cast<uint8_t>(), size, position, export_name);
}

EXPORT(int, _sceIoPreadAsync) {
    TRACY_FUNC(_sceIoPreadAsync);
    return UNIMPLEMENTED();
}

EXPORT(SceSSize, _sceIoPwrite, SceUID fd, Ptr<const void> buf, SceSize size, Ptr<const _sceIoOffsetOpt> offset) {
    TRACY_FUNC(_sceIoPwrite, fd, buf, size, offset);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    std::array<SceUInt32, 4> block{};
    if (!offset || !read_guest_memory(context->thread->cpu->mem, offset.address(), block.data(), sizeof(block)))
        return RET_ERROR(SCE_KERNEL_ERROR_INVALID_MEMORY_ACCESS);
    const SceOff position = static_cast<SceOff>((static_cast<uint64_t>(block[1]) << 32) | block[0]);
    return pwrite_file_guest(*context->io, context->thread->cpu->mem, fd, buf.cast<const uint8_t>(), size, position, export_name);
}

EXPORT(int, _sceIoPwriteAsync) {
    TRACY_FUNC(_sceIoPwriteAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoRemove, Ptr<const char> path) {
    TRACY_FUNC(_sceIoRemove, path);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return remove_file_guest(*context->io, context->thread->cpu->mem, path, emuenv.vita_fs_path, export_name);
}

EXPORT(int, _sceIoRemoveAsync) {
    TRACY_FUNC(_sceIoRemoveAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoRename, Ptr<const char> old_name, Ptr<const char> new_name) {
    TRACY_FUNC(_sceIoRename, old_name, new_name);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return rename_guest(*context->io, context->thread->cpu->mem, old_name, new_name, emuenv.vita_fs_path, export_name);
}

EXPORT(int, _sceIoRenameAsync) {
    TRACY_FUNC(_sceIoRenameAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoRmdir, Ptr<const char> path) {
    TRACY_FUNC(_sceIoRmdir, path);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return remove_dir_guest(*context->io, context->thread->cpu->mem, path, emuenv.vita_fs_path, export_name);
}

EXPORT(int, _sceIoRmdirAsync) {
    TRACY_FUNC(_sceIoRmdirAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, _sceIoSync, Ptr<const char> device, int flag) {
    TRACY_FUNC(_sceIoSync, device, flag);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return sync_device_guest(*context->io, context->thread->cpu->mem, device, flag, export_name);
}

EXPORT(int, _sceIoSyncAsync) {
    TRACY_FUNC(_sceIoSyncAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoCancel) {
    TRACY_FUNC(sceIoCancel);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoChstatByFdAsync) {
    TRACY_FUNC(sceIoChstatByFdAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoClose, const SceUID fd) {
    TRACY_FUNC(sceIoClose, fd);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    const auto identity = emuenv.kernel.get_process_identity(context->thread->cpu->mem);
    const int result = close_file(*context->io, fd, export_name);
    if (result >= 0 && identity)
        release_file_flock(identity->pid, fd);
    return result;
}

EXPORT(int, sceIoCloseAsync) {
    TRACY_FUNC(sceIoCloseAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoComplete, SceUID request_id) {
    TRACY_FUNC(sceIoComplete, request_id);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return complete_async_io(*context->io, request_id, export_name);
}

EXPORT(int, sceIoDclose, const SceUID fd) {
    TRACY_FUNC(sceIoDclose, fd);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return close_dir(*context->io, fd, export_name);
}

EXPORT(int, sceIoDcloseAsync) {
    TRACY_FUNC(sceIoDcloseAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoDopenAsync) {
    TRACY_FUNC(sceIoDopenAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoDreadAsync) {
    TRACY_FUNC(sceIoDreadAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoFlockForSystem, SceUID fd, int operation) {
    TRACY_FUNC(sceIoFlockForSystem, fd, operation);
    if (operation != IO_FLOCK_UNLOCK && operation != IO_FLOCK_SHARED
        && operation != IO_FLOCK_RESERVED && operation != IO_FLOCK_EXCLUSIVE) {
        LOG_ERROR("sceIoFlockForSystem received unsupported operation {}", log_hex(operation));
        return RET_ERROR(SCE_ERROR_ERRNO_EINVAL);
    }

    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    const auto identity = emuenv.kernel.get_process_identity(context->thread->cpu->mem);
    if (!identity) {
        LOG_ERROR("sceIoFlockForSystem could not identify the calling process");
        return RET_ERROR(SCE_KERNEL_ERROR_ERROR);
    }

    std::shared_ptr<FileStats> file;
    {
        const std::lock_guard lock(context->io->fd_mutex);
        const auto it = context->io->std_files.find(fd);
        if (it == context->io->std_files.end())
            return RET_ERROR(SCE_ERROR_ERRNO_EBADFD);
        file = it->second;
    }
    std::string path;
    {
        const std::lock_guard lock(file->mutex);
        if (file->closed || !file->is_regular_file())
            return RET_ERROR(SCE_ERROR_ERRNO_EBADFD);
        path = file->get_system_location().generic_string();
    }
    if (path.empty()) {
        LOG_ERROR("sceIoFlockForSystem received a file descriptor without a system path");
        return RET_ERROR(SCE_ERROR_ERRNO_EBADFD);
    }

    const FileLockOwner owner{ identity->pid, fd };
    const std::lock_guard lock(file_flocks_mutex);
    auto file_locks = file_flocks.find(path);
    if (operation == IO_FLOCK_UNLOCK) {
        if (file_locks != file_flocks.end()) {
            file_locks->second.erase(owner);
            if (file_locks->second.empty())
                file_flocks.erase(file_locks);
        }
        LOG_TRACE("sceIoFlockForSystem released fd {} for process {}", fd, identity->pid);
        return 0;
    }

    auto &owners = file_flocks[path];
    for (const auto &[other_owner, other_operation] : owners) {
        if (other_owner == owner)
            continue;
        if (operation == IO_FLOCK_EXCLUSIVE
            || other_operation == IO_FLOCK_EXCLUSIVE
            || (operation == IO_FLOCK_RESERVED && other_operation == IO_FLOCK_RESERVED)) {
            LOG_DEBUG("sceIoFlockForSystem operation {} would block for fd {} (held by process {})",
                log_hex(operation), fd, other_owner.first);
            return RET_ERROR(SCE_KERNEL_ERROR_IO_WOULD_BLOCK);
        }
    }
    owners[owner] = operation;
    LOG_TRACE("sceIoFlockForSystem operation {} acquired for fd {} in process {}",
        log_hex(operation), fd, identity->pid);
    return 0;
}

EXPORT(int, sceIoGetPriority) {
    TRACY_FUNC(sceIoGetPriority);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoGetPriorityForSystem) {
    TRACY_FUNC(sceIoGetPriorityForSystem);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoGetProcessDefaultPriority) {
    TRACY_FUNC(sceIoGetProcessDefaultPriority);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoGetThreadDefaultPriority) {
    TRACY_FUNC(sceIoGetThreadDefaultPriority);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoGetThreadDefaultPriorityForSystem) {
    TRACY_FUNC(sceIoGetThreadDefaultPriorityForSystem);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoGetstatByFdAsync) {
    TRACY_FUNC(sceIoGetstatByFdAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoLseek32, const SceUID fd, const int32_t offset, const SceIoSeekMode whence) {
    TRACY_FUNC(sceIoLseek32, fd, offset, whence);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return static_cast<int>(seek_file(fd, offset, whence, *context->io, export_name));
}

EXPORT(int, sceIoRead, const SceUID fd, Ptr<uint8_t> data, const SceSize size) {
    TRACY_FUNC(sceIoRead, fd, data, size);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return read_file_guest(*context->io, context->thread->cpu->mem, fd, data, size, export_name);
}

EXPORT(int, sceIoReadAsync, SceUID fd, Ptr<uint8_t> data, SceSize size, Ptr<uint8_t> result) {
    TRACY_FUNC(sceIoReadAsync, fd, data.address(), size, result.address());
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return read_file_async(*context->io, emuenv.kernel, context->thread->cpu->mem, thread_id, fd, data, size, result, export_name);
}

EXPORT(int, sceIoSetPriority) {
    TRACY_FUNC(sceIoSetPriority);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoSetPriorityForSystem) {
    TRACY_FUNC(sceIoSetPriorityForSystem);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoSetProcessDefaultPriority) {
    TRACY_FUNC(sceIoSetProcessDefaultPriority);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoSetThreadDefaultPriority) {
    TRACY_FUNC(sceIoSetThreadDefaultPriority);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoSetThreadDefaultPriorityForSystem) {
    TRACY_FUNC(sceIoSetThreadDefaultPriorityForSystem);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    if (emuenv.kernel.is_primary_address_space(caller->cpu->mem))
        return UNIMPLEMENTED();
    STUBBED("System I/O thread priorities are not emulated");
    return SCE_KERNEL_OK;
}

EXPORT(int, sceIoSyncByFd, const SceUID fd, const int flag) {
    TRACY_FUNC(sceIoSyncByFd, fd, flag);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return sync_file(*context->io, fd, flag, export_name);
}

EXPORT(int, sceIoSyncByFdAsync) {
    TRACY_FUNC(sceIoSyncByFdAsync);
    return UNIMPLEMENTED();
}

EXPORT(int, sceIoWrite, const SceUID fd, Ptr<const uint8_t> data, const SceSize size) {
    TRACY_FUNC(sceIoWrite, fd, data, size);
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return write_file_guest(*context->io, context->thread->cpu->mem, fd, data, size, export_name);
}

EXPORT(SceUID, sceIoWriteAsync, const SceUID fd, Ptr<const uint8_t> data, const SceSize size, Ptr<uint8_t> result) {
    TRACY_FUNC(sceIoWriteAsync, fd, data.address(), size, result.address());
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    return write_file_async(*context->io, emuenv.kernel, context->thread->cpu->mem, thread_id, fd, data, size, result, export_name);
}

EXPORT(int, SceIofilemgrForDriver_CFAECF18, Ptr<void> callback) {
    TRACY_FUNC(SceIofilemgrForDriver_CFAECF18, callback);
    if (!register_driver_callback(emuenv, thread_id, 0xCFAECF18, callback))
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    return SCE_KERNEL_OK;
}
