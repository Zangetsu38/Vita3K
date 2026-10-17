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

#include "SceFios2Kernel.h"
#include <module/module.h>

EXPORT(int, ksceFiosKernelOverlayAdd, Ptr<const SceFiosProcessOverlay> pOverlay, Ptr<SceUID> pOutID) {
    return CALL_EXPORT(_sceFiosKernelOverlayAdd, pOverlay, pOutID);
}

EXPORT(int, ksceFiosKernelOverlayAddForProcess, SceUID pid, Ptr<const SceFiosProcessOverlay> pOverlay, Ptr<SceUID> pOutID) {
    return CALL_EXPORT(_sceFiosKernelOverlayAddForProcess, pid, pOverlay, pOutID);
}

EXPORT(int, ksceFiosKernelOverlayGetInfo, SceUID id, Ptr<SceFiosProcessOverlay> pOutOverlay) {
    return CALL_EXPORT(_sceFiosKernelOverlayGetInfo, id, pOutOverlay);
}

EXPORT(int, ksceFiosKernelOverlayGetInfoForProcess, SceUID pid, SceUID id, Ptr<SceFiosProcessOverlay> pOutOverlay) {
    return CALL_EXPORT(_sceFiosKernelOverlayGetInfoForProcess, pid, id, pOutOverlay);
}

EXPORT(int, ksceFiosKernelOverlayGetList, SceUID pid, SceUInt8 min_order, SceUInt8 max_order, Ptr<const void> args) {
    return CALL_EXPORT(_sceFiosKernelOverlayGetList, pid, min_order, max_order, args);
}

EXPORT(int, ksceFiosKernelOverlayGetRecommendedScheduler) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceFiosKernelOverlayModify) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceFiosKernelOverlayModifyForProcess) {
    return UNIMPLEMENTED();
}

EXPORT(int, ksceFiosKernelOverlayRemove, SceUID id) {
    return CALL_EXPORT(_sceFiosKernelOverlayRemove, id);
}

EXPORT(int, ksceFiosKernelOverlayRemoveForProcess, SceUID pid, SceUID id) {
    return CALL_EXPORT(_sceFiosKernelOverlayRemoveForProcess, pid, id);
}

EXPORT(int, ksceFiosKernelOverlayResolveSync, SceUID pid, int resolveFlag, Ptr<const char> pInPath, Ptr<char> pOutPath, SceSize maxPath) {
    return CALL_EXPORT(_sceFiosKernelOverlayResolveSyncForDriver, pid, resolveFlag, pInPath, pOutPath, maxPath);
}

EXPORT(int, ksceFiosKernelOverlayResolveWithRangeSync, SceUID pid, int resolveFlag, Ptr<const char> pInPath, Ptr<const void> opt) {
    return CALL_EXPORT(_sceFiosKernelOverlayResolveWithRangeSync, pid, resolveFlag, pInPath, opt);
}

EXPORT(int, ksceFiosKernelOverlayThreadIsDisabled) {
    return CALL_EXPORT(_sceFiosKernelOverlayThreadIsDisabled);
}

EXPORT(int, ksceFiosKernelOverlayThreadSetDisabled, int disabled) {
    return CALL_EXPORT(_sceFiosKernelOverlayThreadSetDisabled, disabled);
}
