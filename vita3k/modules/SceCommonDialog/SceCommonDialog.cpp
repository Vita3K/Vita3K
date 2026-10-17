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

#include <module/module.h>

#include <../SceAppMgr/SceAppMgr.h>

#include <appmgr/functions.h>
#include <dialog/state.h>
#include <dialog/types.h>
#include <emuenv/app_util.h>
#include <ime/functions.h>
#include <io/device.h>
#include <io/functions.h>
#include <io/vfs.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <kernel/types.h>
#include <lang/state.h>
#include <mem/functions.h>
#include <net/state.h>
#include <packages/functions.h>
#include <util/log.h>
#include <util/string_utils.h>

#include <algorithm>
#include <mutex>
#include <span>
#include <string>
#include <utility>

#ifdef __ANDROID__
#include <ime/keyboard.h>
#endif

#include <util/tracy.h>
TRACY_MODULE_NAME(SceCommonDialog);

namespace {
void complete_trophy_setup_dialog(DialogState &dialog) {
    std::lock_guard<std::recursive_mutex> lock(dialog.mutex);
    if (dialog.type != TROPHY_SETUP_DIALOG || dialog.status != SCE_COMMON_DIALOG_STATUS_RUNNING)
        return;

    if (std::chrono::steady_clock::now() < dialog.trophy.done)
        return;

    dialog.status = SCE_COMMON_DIALOG_STATUS_FINISHED;
    dialog.result = SCE_COMMON_DIALOG_RESULT_OK;
}
} // namespace

template <>
std::string to_debug_str<SceMsgDialogProgressBarTarget>(const MemState &mem, SceMsgDialogProgressBarTarget type) {
    switch (type) {
    case SCE_MSG_DIALOG_PROGRESSBAR_TARGET_BAR_DEFAULT:
        return "SCE_MSG_DIALOG_PROGRESSBAR_TARGET_BAR_DEFAULT";
    }
    return std::to_string(type);
}

template <>
std::string to_debug_str<SceSaveDataDialogProgressBarTarget>(const MemState &mem, SceSaveDataDialogProgressBarTarget type) {
    switch (type) {
    case SCE_SAVEDATA_DIALOG_PROGRESSBAR_TARGET_BAR_DEFAULT:
        return "SCE_SAVEDATA_DIALOG_PROGRESSBAR_TARGET_BAR_DEFAULT";
    }
    return std::to_string(type);
}

EXPORT(int, sceCameraImportDialogAbort) {
    TRACY_FUNC(sceCameraImportDialogAbort);
    return UNIMPLEMENTED();
}

EXPORT(int, sceCameraImportDialogGetResult) {
    TRACY_FUNC(sceCameraImportDialogGetResult);
    return UNIMPLEMENTED();
}

EXPORT(int, sceCameraImportDialogGetStatus) {
    TRACY_FUNC(sceCameraImportDialogGetStatus);
    return UNIMPLEMENTED();
}

EXPORT(int, sceCameraImportDialogInit) {
    TRACY_FUNC(sceCameraImportDialogInit);
    return UNIMPLEMENTED();
}

EXPORT(int, sceCameraImportDialogTerm) {
    TRACY_FUNC(sceCameraImportDialogTerm);
    return UNIMPLEMENTED();
}

EXPORT(int, sceCommonDialog_B7D4C911) {
    STUBBED("Return 2");
    return 2;
}

EXPORT(SceUID, sceCommonDialogGetWorkerThreadId) {
    TRACY_FUNC(sceCommonDialogGetWorkerThreadId);
    return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
}

EXPORT(int, sceCommonDialogIsRunning) {
    TRACY_FUNC(sceCommonDialogIsRunning);
    return UNIMPLEMENTED();
}

EXPORT(int, sceCommonDialogSetConfigParam) {
    TRACY_FUNC(sceCommonDialogSetConfigParam);
    return UNIMPLEMENTED();
}

EXPORT(int, sceCommonDialogUpdate) {
    TRACY_FUNC(sceCommonDialogUpdate);
    return 0;
}

EXPORT(int, sceCompanionUtilDialogAbort) {
    TRACY_FUNC(sceCompanionUtilDialogAbort);
    return UNIMPLEMENTED();
}

EXPORT(int, sceCompanionUtilDialogGetResult) {
    TRACY_FUNC(sceCompanionUtilDialogGetResult);
    return UNIMPLEMENTED();
}

EXPORT(int, sceCompanionUtilDialogGetStatus) {
    TRACY_FUNC(sceCompanionUtilDialogGetStatus);
    return UNIMPLEMENTED();
}

EXPORT(int, sceCompanionUtilDialogInit) {
    TRACY_FUNC(sceCompanionUtilDialogInit);
    return UNIMPLEMENTED();
}

EXPORT(int, sceCompanionUtilDialogTerm) {
    TRACY_FUNC(sceCompanionUtilDialogTerm);
    return UNIMPLEMENTED();
}

EXPORT(int, sceCrossControllerDialogAbort) {
    TRACY_FUNC(sceCrossControllerDialogAbort);
    return UNIMPLEMENTED();
}

EXPORT(int, sceCrossControllerDialogGetResult) {
    TRACY_FUNC(sceCrossControllerDialogGetResult);
    return UNIMPLEMENTED();
}

EXPORT(int, sceCrossControllerDialogGetStatus) {
    TRACY_FUNC(sceCrossControllerDialogGetStatus);
    return UNIMPLEMENTED();
}

EXPORT(int, sceCrossControllerDialogInit) {
    TRACY_FUNC(sceCrossControllerDialogInit);
    return UNIMPLEMENTED();
}

EXPORT(int, sceCrossControllerDialogTerm) {
    TRACY_FUNC(sceCrossControllerDialogTerm);
    return UNIMPLEMENTED();
}

// Returns the status of the IME dialog, NONE without one. The first time it is finished, the text goes to the buffer of
// the game. That is not done where the dialog ends, since a write to guest memory can wait for the render thread, which
// locks the dialog.
static SceCommonDialogStatus update_ime_dialog(EmuEnvState &emuenv) {
    DialogState &dialog = emuenv.common_dialog;
    const std::lock_guard<std::recursive_mutex> text_lock(dialog.entered_text_mutex);
    uint16_t *result = nullptr;
    std::u16string text;
    {
        const std::lock_guard<std::recursive_mutex> lock(dialog.mutex);
        if (dialog.type != IME_DIALOG)
            return SCE_COMMON_DIALOG_STATUS_NONE;
        if (dialog.status != SCE_COMMON_DIALOG_STATUS_FINISHED)
            return dialog.status;
        if (dialog.ime.status == SCE_IME_DIALOG_BUTTON_ENTER && dialog.ime.result) {
            result = std::exchange(dialog.ime.result, nullptr);
            text = std::move(dialog.ime.entered_text);
        }
    }
    if (result)
        std::ranges::copy_n(text.c_str(), text.size() + 1, result);
    return SCE_COMMON_DIALOG_STATUS_FINISHED;
}

EXPORT(int, sceImeDialogAbort) {
    TRACY_FUNC(sceImeDialogAbort);
    // The game can free its buffer after this, so no other thread may still copy the text to it
    const std::lock_guard<std::recursive_mutex> text_lock(emuenv.common_dialog.entered_text_mutex);
    {
        const std::lock_guard<std::recursive_mutex> lock(emuenv.common_dialog.mutex);
        if (emuenv.common_dialog.type != IME_DIALOG)
            return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_IN_USE);

        emuenv.common_dialog.active_ime = nullptr;
        emuenv.common_dialog.status = SCE_COMMON_DIALOG_STATUS_FINISHED;
        emuenv.common_dialog.result = SCE_COMMON_DIALOG_RESULT_ABORTED;
    }
    // The game still gets the text if it was entered before
    update_ime_dialog(emuenv);
#ifdef __ANDROID__
    ime::set_keyboard_active(is_any_ime_active(emuenv));
#endif
    return 0;
}

EXPORT(int, sceImeDialogGetResult, SceImeDialogResult *result) {
    TRACY_FUNC(sceImeDialogGetResult, result);
    if (update_ime_dialog(emuenv) != SCE_COMMON_DIALOG_STATUS_FINISHED)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_FINISHED);

    result->result = emuenv.common_dialog.result;
    result->button = emuenv.common_dialog.ime.status;
    return 0;
}

EXPORT(int, sceImeDialogGetStatus) {
    TRACY_FUNC(sceImeDialogGetStatus);
    return update_ime_dialog(emuenv);
}

EXPORT(int, sceImeDialogInit, const Ptr<SceImeDialogParam> param) {
    TRACY_FUNC(sceImeDialogInit, param);
    std::unique_lock lock(emuenv.common_dialog.mutex);
    if (emuenv.common_dialog.type != NO_DIALOG)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_BUSY);

    // Without the lock, a read of guest memory can wait for the render thread too
    lock.unlock();
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    MemState &mem = caller->cpu->mem;
    const SceImeDialogParam *param_data = param.get(mem);
    if (!param_data)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_INVALID_ARGUMENT);
    const SceImeDialogParam p = *param_data;
    const auto title_data = p.title.cast<char16_t>().get(mem);
    std::u16string title = title_data ? title_data : u"";
    const auto text_data = p.initialText.cast<char16_t>().get(mem);
    std::u16string text = text_data ? text_data : u"";
    const auto result_buffer = p.inputTextBuffer.get(mem);

    lock.lock();
    // Another thread can have started one meanwhile
    if (emuenv.common_dialog.type != NO_DIALOG)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_BUSY);

    emuenv.common_dialog.status = SCE_COMMON_DIALOG_STATUS_RUNNING;
    emuenv.common_dialog.type = IME_DIALOG;

    emuenv.common_dialog.ime.status = SCE_IME_DIALOG_BUTTON_NONE;
    snprintf(emuenv.common_dialog.ime.title, sizeof(emuenv.common_dialog.ime.title), "%s", string_utils::utf16_to_utf8(title).c_str());
    snprintf(emuenv.common_dialog.ime.text, sizeof(emuenv.common_dialog.ime.text), "%s", string_utils::utf16_to_utf8(text).c_str());
    emuenv.common_dialog.ime.max_length = p.maxTextLength;
    emuenv.common_dialog.ime.multiline = (p.option & SCE_IME_OPTION_MULTILINE);
    emuenv.common_dialog.ime.cancelable = (p.dialogMode == SCE_IME_DIALOG_DIALOG_MODE_WITH_CANCEL);
    emuenv.common_dialog.ime.result = result_buffer;

    // The dialog edits synchronously, independently of the guest event queue.
    auto &ime = emuenv.common_dialog.active_ime;
    ime = std::make_shared<Ime>();
    ime->param.maxTextLength = p.maxTextLength;
    ime->replace_text(std::move(text));

#ifdef __ANDROID__
    ime::set_keyboard_active(true);
#endif

    return 0;
}

EXPORT(int, sceImeDialogTerm) {
    TRACY_FUNC(sceImeDialogTerm);
    // For the same reason as in sceImeDialogAbort
    const std::lock_guard<std::recursive_mutex> text_lock(emuenv.common_dialog.entered_text_mutex);
    const SceCommonDialogStatus status = update_ime_dialog(emuenv);
    if (status == SCE_COMMON_DIALOG_STATUS_NONE)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_IN_USE);
    if (status != SCE_COMMON_DIALOG_STATUS_FINISHED)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_FINISHED);

    std::lock_guard<std::recursive_mutex> lock(emuenv.common_dialog.mutex);
    emuenv.common_dialog.active_ime = nullptr;
    emuenv.common_dialog.status = SCE_COMMON_DIALOG_STATUS_NONE;
    emuenv.common_dialog.type = NO_DIALOG;

#ifdef __ANDROID__
    ime::set_keyboard_active(is_any_ime_active(emuenv));
#endif

    return 0;
}

EXPORT(int, sceMsgDialogAbort) {
    TRACY_FUNC(sceMsgDialogAbort);
    if (emuenv.common_dialog.type != MESSAGE_DIALOG)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_IN_USE);

    std::lock_guard<std::recursive_mutex> lock(emuenv.common_dialog.mutex);
    emuenv.common_dialog.status = SCE_COMMON_DIALOG_STATUS_FINISHED;
    emuenv.common_dialog.result = SCE_COMMON_DIALOG_RESULT_ABORTED;
    return 0;
}

EXPORT(int, sceMsgDialogClose) {
    TRACY_FUNC(sceMsgDialogClose);
    if (emuenv.common_dialog.type != MESSAGE_DIALOG || emuenv.common_dialog.status != SCE_COMMON_DIALOG_STATUS_RUNNING)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_RUNNING);

    std::lock_guard<std::recursive_mutex> lock(emuenv.common_dialog.mutex);
    emuenv.common_dialog.status = SCE_COMMON_DIALOG_STATUS_FINISHED;
    emuenv.common_dialog.result = SCE_COMMON_DIALOG_RESULT_OK;
    return 0;
}

EXPORT(int, sceMsgDialogGetResult, Ptr<SceMsgDialogResult> result) {
    TRACY_FUNC(sceMsgDialogGetResult, result.address());
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);

    if (emuenv.common_dialog.type != MESSAGE_DIALOG || emuenv.common_dialog.status != SCE_COMMON_DIALOG_STATUS_FINISHED)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_FINISHED);

    const MemState &mem = caller->cpu->mem;
    if (!result)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NULL);
    if (!result.valid(mem))
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_INVALID_ARGUMENT);
    SceMsgDialogResult *result_data = result.get(mem);
    if (!result_data)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_INVALID_ARGUMENT);

    result_data->result = emuenv.common_dialog.result;
    result_data->mode = emuenv.common_dialog.msg.mode;
    result_data->buttonId = emuenv.common_dialog.msg.status;
    return 0;
}

EXPORT(int, sceMsgDialogGetStatus) {
    TRACY_FUNC(sceMsgDialogGetStatus);
    if (emuenv.common_dialog.type != MESSAGE_DIALOG)
        return SCE_COMMON_DIALOG_STATUS_NONE;

    return emuenv.common_dialog.status;
}

EXPORT(int, sceMsgDialogInit, const Ptr<SceMsgDialogParam> param) {
    TRACY_FUNC(sceMsgDialogInit, param.address());
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const MemState &mem = caller->cpu->mem;
    if (!param)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NULL);
    if (!param.valid(mem))
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_INVALID_ARGUMENT);

    if (emuenv.common_dialog.type != NO_DIALOG)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_BUSY);

    std::lock_guard<std::recursive_mutex> lock(emuenv.common_dialog.mutex);

    SceMsgDialogParam *p = param.get(mem);
    SceMsgDialogUserMessageParam *up;
    SceMsgDialogButtonsParam *bp;
    SceMsgDialogProgressBarParam *pp;

    emuenv.common_dialog.status = SCE_COMMON_DIALOG_STATUS_RUNNING;
    emuenv.common_dialog.type = MESSAGE_DIALOG;
    emuenv.common_dialog.msg.has_progress_bar = false;

    emuenv.common_dialog.msg.mode = p->mode;
    emuenv.common_dialog.msg.status = SCE_MSG_DIALOG_BUTTON_ID_INVALID;

    const auto &CANCEL = lang::get(lang::str::cancel);

    switch (p->mode) {
    case SCE_MSG_DIALOG_MODE_USER_MSG:
        up = p->userMsgParam.get(mem);
        emuenv.common_dialog.msg.message = reinterpret_cast<char *>(up->msg.get(mem));
        switch (up->buttonType) {
        case SCE_MSG_DIALOG_BUTTON_TYPE_OK:
            emuenv.common_dialog.msg.btn_num = 1;
            emuenv.common_dialog.msg.btn[0] = lang::get(lang::str::ok);
            emuenv.common_dialog.msg.btn_val[0] = SCE_MSG_DIALOG_BUTTON_ID_OK;
            break;
        case SCE_MSG_DIALOG_BUTTON_TYPE_YESNO:
            emuenv.common_dialog.msg.btn_num = 2;
            emuenv.common_dialog.msg.btn[0] = lang::get(lang::str::yes);
            emuenv.common_dialog.msg.btn_val[0] = SCE_MSG_DIALOG_BUTTON_ID_YES;
            emuenv.common_dialog.msg.btn[1] = lang::get(lang::str::no);
            emuenv.common_dialog.msg.btn_val[1] = SCE_MSG_DIALOG_BUTTON_ID_NO;
            break;
        case SCE_MSG_DIALOG_BUTTON_TYPE_NONE:
            emuenv.common_dialog.msg.btn_num = 0;
            break;
        case SCE_MSG_DIALOG_BUTTON_TYPE_OK_CANCEL:
            emuenv.common_dialog.msg.btn_num = 2;
            emuenv.common_dialog.msg.btn[0] = lang::get(lang::str::ok);
            emuenv.common_dialog.msg.btn_val[0] = SCE_MSG_DIALOG_BUTTON_ID_OK;
            emuenv.common_dialog.msg.btn[1] = CANCEL;
            emuenv.common_dialog.msg.btn_val[1] = SCE_MSG_DIALOG_BUTTON_ID_NO;
            break;
        case SCE_MSG_DIALOG_BUTTON_TYPE_CANCEL:
            emuenv.common_dialog.msg.btn_num = 1;
            emuenv.common_dialog.msg.btn[0] = CANCEL;
            emuenv.common_dialog.msg.btn_val[0] = SCE_MSG_DIALOG_BUTTON_ID_INVALID;
            break;
        case SCE_MSG_DIALOG_BUTTON_TYPE_3BUTTONS:
            bp = up->buttonParam.get(mem);
            emuenv.common_dialog.msg.btn_num = 3;
            emuenv.common_dialog.msg.btn[0] = bp->msg1.get(mem);
            emuenv.common_dialog.msg.btn_val[0] = SCE_MSG_DIALOG_BUTTON_ID_YES;
            emuenv.common_dialog.msg.btn[1] = bp->msg2.get(mem);
            emuenv.common_dialog.msg.btn_val[1] = SCE_MSG_DIALOG_BUTTON_ID_NO;
            emuenv.common_dialog.msg.btn[2] = bp->msg3.get(mem);
            emuenv.common_dialog.msg.btn_val[2] = SCE_MSG_DIALOG_BUTTON_ID_RETRY;
            break;
        }
        break;
    case SCE_MSG_DIALOG_MODE_SYSTEM_MSG:
        // TODO: implement the remaining system message types
        switch (p->sysMsgParam.get(mem)->sysMsgType) {
        case SCE_MSG_DIALOG_SYSMSG_TYPE_WAIT:
        case SCE_MSG_DIALOG_SYSMSG_TYPE_WAIT_SMALL:
            emuenv.common_dialog.msg.message = lang::get(lang::str::please_wait);
            emuenv.common_dialog.msg.btn_num = 0;
            break;
        case SCE_MSG_DIALOG_SYSMSG_TYPE_NOSPACE:
            emuenv.common_dialog.msg.message = lang::get(lang::str::not_free_space);
            emuenv.common_dialog.msg.btn_num = 0;
            break;
        case SCE_MSG_DIALOG_SYSMSG_TYPE_MAGNETIC_CALIBRATION:
            emuenv.common_dialog.msg.message = "Move away from the source of interference, or adjust the compass by moving your PS Vita system as shown below.";
            emuenv.common_dialog.msg.btn_num = 1;
            emuenv.common_dialog.msg.btn[0] = CANCEL;
            emuenv.common_dialog.msg.btn_val[0] = SCE_MSG_DIALOG_BUTTON_ID_INVALID;
            break;
        case SCE_MSG_DIALOG_SYSMSG_TYPE_MIC_DISABLED:
            emuenv.common_dialog.msg.message = lang::get(lang::str::microphone_disabled);
            emuenv.common_dialog.msg.btn_num = 1;
            emuenv.common_dialog.msg.btn[0] = lang::get(lang::str::ok);
            emuenv.common_dialog.msg.btn_val[0] = SCE_MSG_DIALOG_BUTTON_ID_INVALID;
            break;
        case SCE_MSG_DIALOG_SYSMSG_TYPE_WAIT_CANCEL:
            emuenv.common_dialog.msg.message = lang::get(lang::str::please_wait);
            emuenv.common_dialog.msg.btn[0] = CANCEL;
            emuenv.common_dialog.msg.btn_val[0] = SCE_MSG_DIALOG_BUTTON_ID_NO;
            emuenv.common_dialog.msg.btn_num = 1;
            break;
        case SCE_MSG_DIALOG_SYSMSG_TYPE_NEED_MC_CONTINUE:
            emuenv.common_dialog.msg.message = "Cannot continue the application. No memory card is inserted.";
            emuenv.common_dialog.msg.btn_num = 0;
            break;
        case SCE_MSG_DIALOG_SYSMSG_TYPE_NEED_MC_OPERATION:
            emuenv.common_dialog.msg.message = "Cannot perform this operation. No memory card is inserted.";
            emuenv.common_dialog.msg.btn_num = 0;
            break;
        case SCE_MSG_DIALOG_SYSMSG_TYPE_NOSPACE_CONTINUABLE:
            emuenv.common_dialog.msg.message = fmt::format(fmt::runtime(lang::get(lang::str::not_free_space)), "8000 KB");
            emuenv.common_dialog.msg.btn_num = 1;
            emuenv.common_dialog.msg.btn[0] = lang::get(lang::str::ok);
            emuenv.common_dialog.msg.btn_val[0] = SCE_MSG_DIALOG_BUTTON_ID_OK;
            break;
        case SCE_MSG_DIALOG_SYSMSG_TYPE_TRC_MIC_DISABLED:
            emuenv.common_dialog.msg.message = lang::get(lang::str::microphone_disabled);
            emuenv.common_dialog.msg.btn_num = 1;
            emuenv.common_dialog.msg.btn[0] = lang::get(lang::str::ok);
            emuenv.common_dialog.msg.btn_val[0] = SCE_MSG_DIALOG_BUTTON_ID_OK;
            break;
        case SCE_MSG_DIALOG_SYSMSG_TYPE_TRC_WIFI_REQUIRED_OPERATION:
            emuenv.common_dialog.msg.message = "You must use Wi-Fi to do this.";
            emuenv.common_dialog.msg.btn_num = 0;
            break;
        case SCE_MSG_DIALOG_SYSMSG_TYPE_TRC_WIFI_REQUIRED_APPLICATION:
            emuenv.common_dialog.msg.message = "You must use Wi-Fi to use this application.";
            emuenv.common_dialog.msg.btn_num = 0;
            break;
        case SCE_MSG_DIALOG_SYSMSG_TYPE_TRC_EMPTY_STORE:
            emuenv.common_dialog.msg.message = "No content is available yet.";
            emuenv.common_dialog.msg.btn_num = 0;
            break;
        case SCE_MSG_DIALOG_SYSMSG_TYPE_INVALID:
        default:
            LOG_ERROR("Attempt to init message dialog with unknown system message mode: {}", log_hex(p->sysMsgParam.get(mem)->sysMsgType));
        }
        break;
    case SCE_MSG_DIALOG_MODE_ERROR_CODE:
        emuenv.common_dialog.msg.message = fmt::format(fmt::runtime(lang::get(lang::str::an_error_occurred)), log_hex(p->errorCodeParam.get(mem)->errorCode));
        emuenv.common_dialog.msg.btn_num = 1;
        emuenv.common_dialog.msg.btn[0] = lang::get(lang::str::ok);
        emuenv.common_dialog.msg.btn_val[0] = SCE_MSG_DIALOG_BUTTON_ID_OK;
        break;
    case SCE_MSG_DIALOG_MODE_PROGRESS_BAR:
        pp = p->progBarParam.get(mem);
        emuenv.common_dialog.msg.bar_percent = 0;
        emuenv.common_dialog.msg.btn_num = 0;
        emuenv.common_dialog.msg.has_progress_bar = true;
        if (pp->msg.get(mem) != nullptr) {
            emuenv.common_dialog.msg.message = reinterpret_cast<char *>(pp->msg.get(mem));
        } else {
            switch (pp->sysMsgParam.sysMsgType) {
            case SCE_MSG_DIALOG_SYSMSG_TYPE_WAIT:
            case SCE_MSG_DIALOG_SYSMSG_TYPE_WAIT_SMALL:
                emuenv.common_dialog.msg.message = lang::get(lang::str::please_wait);
                break;
            case SCE_MSG_DIALOG_SYSMSG_TYPE_WAIT_CANCEL:
                emuenv.common_dialog.msg.message = lang::get(lang::str::please_wait);
                emuenv.common_dialog.msg.btn_num = 1;
                emuenv.common_dialog.msg.btn[0] = CANCEL;
                emuenv.common_dialog.msg.btn_val[0] = SCE_MSG_DIALOG_BUTTON_ID_NO;
                break;
            }
        }
        break;
    case SCE_MSG_DIALOG_MODE_INVALID:
    default:
        LOG_ERROR("Attempt to init message dialog with unknown mode: {}", log_hex(p->mode));
        break;
    }

    return 0;
}

EXPORT(int, sceMsgDialogProgressBarInc, SceMsgDialogProgressBarTarget target, SceUInt32 delta) {
    TRACY_FUNC(sceMsgDialogProgressBarInc, target, delta);
    if (emuenv.common_dialog.type != MESSAGE_DIALOG) {
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_RUNNING);
    }

    if (emuenv.common_dialog.msg.mode != SCE_MSG_DIALOG_MODE_PROGRESS_BAR) {
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_SUPPORTED);
    }
    std::lock_guard<std::recursive_mutex> lock(emuenv.common_dialog.mutex);
    emuenv.common_dialog.msg.bar_percent += delta;
    return 0;
}

EXPORT(int, sceMsgDialogProgressBarSetMsg, SceMsgDialogProgressBarTarget target, Ptr<const SceChar8> msg) {
    TRACY_FUNC(sceMsgDialogProgressBarSetMsg, target, msg.address());
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_KERNEL_ERROR_UNKNOWN_THREAD_ID);
    const MemState &mem = caller->cpu->mem;
    if (!msg)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NULL);
    if (!msg.valid(mem))
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_INVALID_ARGUMENT);
    const SceChar8 *message = msg.get(mem);
    if (!message)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_INVALID_ARGUMENT);

    if (emuenv.common_dialog.type != MESSAGE_DIALOG) {
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_RUNNING);
    }

    if (emuenv.common_dialog.msg.mode != SCE_MSG_DIALOG_MODE_PROGRESS_BAR) {
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_SUPPORTED);
    }
    std::lock_guard<std::recursive_mutex> lock2(emuenv.common_dialog.mutex);
    emuenv.common_dialog.msg.message = reinterpret_cast<const char *>(message);
    return 0;
}

EXPORT(int, sceMsgDialogProgressBarSetValue, SceMsgDialogProgressBarTarget target, SceUInt32 rate) {
    TRACY_FUNC(sceMsgDialogProgressBarSetValue, target, rate);
    if (emuenv.common_dialog.type != MESSAGE_DIALOG) {
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_RUNNING);
    }

    if (emuenv.common_dialog.msg.mode != SCE_MSG_DIALOG_MODE_PROGRESS_BAR) {
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_SUPPORTED);
    }
    std::lock_guard<std::recursive_mutex> lock3(emuenv.common_dialog.mutex);
    emuenv.common_dialog.msg.bar_percent = rate;
    if (emuenv.common_dialog.msg.bar_percent > 100) {
        emuenv.common_dialog.msg.bar_percent = 100;
    }
    return 0;
}

EXPORT(int, sceMsgDialogTerm) {
    TRACY_FUNC(sceMsgDialogTerm);
    if (emuenv.common_dialog.type != MESSAGE_DIALOG)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_IN_USE);

    if (emuenv.common_dialog.status != SCE_COMMON_DIALOG_STATUS_FINISHED)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_FINISHED);

    std::lock_guard<std::recursive_mutex> lock(emuenv.common_dialog.mutex);
    emuenv.common_dialog.status = SCE_COMMON_DIALOG_STATUS_NONE;
    emuenv.common_dialog.type = NO_DIALOG;
    return 0;
}

EXPORT(int, sceNetCheckDialogAbort) {
    TRACY_FUNC(sceNetCheckDialogAbort);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNetCheckDialogGetPS3ConnectInfo) {
    TRACY_FUNC(sceNetCheckDialogGetPS3ConnectInfo);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNetCheckDialogGetResult, Ptr<SceNetCheckDialogResult> result) {
    TRACY_FUNC(sceNetCheckDialogGetResult, result.address());
    const auto process_network_context = get_process_network_context(emuenv, thread_id, export_name);
    if (!process_network_context)
        return RET_ERROR(process_network_context.error());

    if (emuenv.common_dialog.type != NETCHECK_DIALOG)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_IN_USE);

    const MemState &mem = process_network_context->thread->cpu->mem;
    if (!result)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NULL);
    if (!result.valid(mem))
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_INVALID_ARGUMENT);
    SceNetCheckDialogResult *result_data = result.get(mem);

    result_data->result = emuenv.common_dialog.result;
    result_data->psnModeSucceeded = 1;

    if (emuenv.common_dialog.netcheck.mode != SCE_NETCHECK_DIALOG_MODE_ADHOC_CONN)
        STUBBED("result->result = 0");

    return 0;
}

EXPORT(int, sceNetCheckDialogGetStatus) {
    TRACY_FUNC(sceNetCheckDialogGetStatus);
    if (emuenv.common_dialog.type != NETCHECK_DIALOG)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_SUPPORTED);

    if (emuenv.common_dialog.netcheck.mode != SCE_NETCHECK_DIALOG_MODE_ADHOC_CONN)
        STUBBED("SCE_COMMON_DIALOG_STATUS_FINISHED");

    return emuenv.common_dialog.status;
}

EXPORT(int, sceNetCheckDialogInit, Ptr<const SceNetCheckDialogParam> param) {
    TRACY_FUNC(sceNetCheckDialogInit, param.address());
    const auto process_network_context = get_process_network_context(emuenv, thread_id, export_name);
    if (!process_network_context)
        return RET_ERROR(process_network_context.error());
    const MemState &mem = process_network_context->thread->cpu->mem;
    if (!param)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NULL);
    if (!param.valid(mem))
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_INVALID_ARGUMENT);
    const SceNetCheckDialogParam *param_data = param.get(mem);
    NetCtlState &process_netctl = *process_network_context->netctl;

    if (emuenv.common_dialog.type != NO_DIALOG)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_BUSY);

    emuenv.common_dialog.type = NETCHECK_DIALOG;
    emuenv.common_dialog.netcheck.mode = param_data->mode;

    switch (param_data->mode) {
    case SCE_NETCHECK_DIALOG_MODE_ADHOC_CONN:
        LOG_INFO("Triggering adhoc thread");
        process_netctl.adhocCondVarReady = true;
        process_netctl.adhocCondVar.notify_all();
        process_netctl.adhocState = SCE_NET_CTL_STATE_CONNECTING;
        emuenv.common_dialog.status = SCE_COMMON_DIALOG_STATUS_RUNNING;
        break;
    default:
        LOG_WARN("sceNetCheckDialogInit: Unsupported mode {}", log_hex(param_data->mode));
        emuenv.common_dialog.status = SCE_COMMON_DIALOG_STATUS_FINISHED;
        emuenv.common_dialog.result = SCE_COMMON_DIALOG_RESULT_OK;
        break;
    }

    return UNIMPLEMENTED();
}

EXPORT(int, sceNetCheckDialogTerm) {
    TRACY_FUNC(sceNetCheckDialogTerm);
    emuenv.common_dialog.status = SCE_COMMON_DIALOG_STATUS_NONE;
    emuenv.common_dialog.type = NO_DIALOG;
    emuenv.common_dialog.netcheck.mode = SCE_NETCHECK_DIALOG_MODE_INVALID;
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpFriendList2DialogAbort) {
    TRACY_FUNC(sceNpFriendList2DialogAbort);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpFriendList2DialogGetResult) {
    TRACY_FUNC(sceNpFriendList2DialogGetResult);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpFriendList2DialogGetStatus) {
    TRACY_FUNC(sceNpFriendList2DialogGetStatus);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpFriendList2DialogInit) {
    TRACY_FUNC(sceNpFriendList2DialogInit);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpFriendList2DialogTerm) {
    TRACY_FUNC(sceNpFriendList2DialogTerm);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpFriendListDialogAbort) {
    TRACY_FUNC(sceNpFriendListDialogAbort);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpFriendListDialogGetResult) {
    TRACY_FUNC(sceNpFriendListDialogGetResult);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpFriendListDialogGetStatus) {
    TRACY_FUNC(sceNpFriendListDialogGetStatus);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpFriendListDialogInit) {
    TRACY_FUNC(sceNpFriendListDialogInit);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpFriendListDialogTerm) {
    TRACY_FUNC(sceNpFriendListDialogTerm);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpMessageDialogAbort) {
    TRACY_FUNC(sceNpMessageDialogAbort);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpMessageDialogGetResult) {
    TRACY_FUNC(sceNpMessageDialogGetResult);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpMessageDialogGetStatus) {
    TRACY_FUNC(sceNpMessageDialogGetStatus);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpMessageDialogInit) {
    TRACY_FUNC(sceNpMessageDialogInit);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpMessageDialogTerm) {
    TRACY_FUNC(sceNpMessageDialogTerm);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpProfileDialogAbort) {
    TRACY_FUNC(sceNpProfileDialogAbort);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpProfileDialogGetResult) {
    TRACY_FUNC(sceNpProfileDialogGetResult);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpProfileDialogGetStatus) {
    TRACY_FUNC(sceNpProfileDialogGetStatus);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpProfileDialogInit) {
    TRACY_FUNC(sceNpProfileDialogInit);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpProfileDialogTerm) {
    TRACY_FUNC(sceNpProfileDialogTerm);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpSnsFacebookDialogAbort) {
    TRACY_FUNC(sceNpSnsFacebookDialogAbort);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpSnsFacebookDialogGetResult) {
    TRACY_FUNC(sceNpSnsFacebookDialogGetResult);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpSnsFacebookDialogGetResultLongToken) {
    TRACY_FUNC(sceNpSnsFacebookDialogGetResultLongToken);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpSnsFacebookDialogGetStatus) {
    TRACY_FUNC(sceNpSnsFacebookDialogGetStatus);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpSnsFacebookDialogInit) {
    TRACY_FUNC(sceNpSnsFacebookDialogInit);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpSnsFacebookDialogTerm) {
    TRACY_FUNC(sceNpSnsFacebookDialogTerm);
    return UNIMPLEMENTED();
}

EXPORT(int, sceNpTrophySetupDialogAbort) {
    TRACY_FUNC(sceNpTrophySetupDialogAbort);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_ILLEGAL_CALLER_THREAD);
    const std::lock_guard lock(emuenv.common_dialog.mutex);
    if (emuenv.common_dialog.type != TROPHY_SETUP_DIALOG || emuenv.common_dialog.trophy_owner != &caller->cpu->mem)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_IN_USE);

    emuenv.common_dialog.status = SCE_COMMON_DIALOG_STATUS_FINISHED;
    emuenv.common_dialog.result = SCE_COMMON_DIALOG_RESULT_ABORTED;
    return 0;
}

EXPORT(int, sceNpTrophySetupDialogGetResult, Ptr<SceNpTrophySetupDialogResult> result) {
    TRACY_FUNC(sceNpTrophySetupDialogGetResult, result);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_ILLEGAL_CALLER_THREAD);
    const std::lock_guard lock(emuenv.common_dialog.mutex);
    complete_trophy_setup_dialog(emuenv.common_dialog);
    if (emuenv.common_dialog.type != TROPHY_SETUP_DIALOG || emuenv.common_dialog.trophy_owner != &caller->cpu->mem || emuenv.common_dialog.status != SCE_COMMON_DIALOG_STATUS_FINISHED)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_FINISHED);

    const SceInt32 value = emuenv.common_dialog.result;
    if (!result || !write_guest_memory(caller->cpu->mem, result.address(), &value, sizeof(value)))
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_INVALID_ARGUMENT);
    return 0;
}

EXPORT(int, sceNpTrophySetupDialogGetStatus) {
    TRACY_FUNC(sceNpTrophySetupDialogGetStatus);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_ILLEGAL_CALLER_THREAD);
    const std::lock_guard lock(emuenv.common_dialog.mutex);
    if (emuenv.common_dialog.type == TROPHY_SETUP_DIALOG && emuenv.common_dialog.trophy_owner != &caller->cpu->mem)
        return SCE_COMMON_DIALOG_STATUS_NONE;
    complete_trophy_setup_dialog(emuenv.common_dialog);
    return emuenv.common_dialog.status;
}

EXPORT(int, sceNpTrophySetupDialogInit, const Ptr<SceNpTrophySetupDialogParam> param) {
    TRACY_FUNC(sceNpTrophySetupDialogInit, param);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_ILLEGAL_CALLER_THREAD);
    SceNpTrophySetupDialogParam parameters{};
    if (!param || !read_guest_memory(caller->cpu->mem, param.address(), &parameters, sizeof(parameters)))
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_INVALID_ARGUMENT);
    const std::lock_guard lock(emuenv.common_dialog.mutex);
    if (emuenv.common_dialog.type != NO_DIALOG)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_BUSY);

    emuenv.common_dialog.status = SCE_COMMON_DIALOG_STATUS_RUNNING;
    emuenv.common_dialog.type = TROPHY_SETUP_DIALOG;
    emuenv.common_dialog.trophy_owner = &caller->cpu->mem;
    const auto delay = std::chrono::milliseconds((parameters.options & 0x01) ? 3000 : 0);
    emuenv.common_dialog.trophy.done = std::chrono::steady_clock::now() + delay;
    return 0;
}

EXPORT(int, sceNpTrophySetupDialogTerm) {
    TRACY_FUNC(sceNpTrophySetupDialogTerm);
    const auto caller = emuenv.kernel.get_thread(thread_id);
    if (!caller)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_ILLEGAL_CALLER_THREAD);
    const std::lock_guard lock(emuenv.common_dialog.mutex);
    complete_trophy_setup_dialog(emuenv.common_dialog);
    if (emuenv.common_dialog.type != TROPHY_SETUP_DIALOG || emuenv.common_dialog.trophy_owner != &caller->cpu->mem)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_IN_USE);

    if (emuenv.common_dialog.status != SCE_COMMON_DIALOG_STATUS_FINISHED)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_FINISHED);

    emuenv.common_dialog.status = SCE_COMMON_DIALOG_STATUS_NONE;
    emuenv.common_dialog.type = NO_DIALOG;
    emuenv.common_dialog.trophy_owner = nullptr;
    return 0;
}

EXPORT(int, scePhotoImportDialogAbort) {
    TRACY_FUNC(scePhotoImportDialogAbort);
    return UNIMPLEMENTED();
}

EXPORT(int, scePhotoImportDialogGetResult) {
    TRACY_FUNC(scePhotoImportDialogGetResult);
    return UNIMPLEMENTED();
}

EXPORT(int, scePhotoImportDialogGetStatus) {
    TRACY_FUNC(scePhotoImportDialogGetStatus);
    return UNIMPLEMENTED();
}

EXPORT(int, scePhotoImportDialogInit) {
    TRACY_FUNC(scePhotoImportDialogInit);
    return UNIMPLEMENTED();
}

EXPORT(int, scePhotoImportDialogTerm) {
    TRACY_FUNC(scePhotoImportDialogTerm);
    return UNIMPLEMENTED();
}

EXPORT(int, scePhotoReviewDialogAbort) {
    TRACY_FUNC(scePhotoReviewDialogAbort);
    return UNIMPLEMENTED();
}

EXPORT(int, scePhotoReviewDialogGetResult) {
    TRACY_FUNC(scePhotoReviewDialogGetResult);
    return UNIMPLEMENTED();
}

EXPORT(int, scePhotoReviewDialogGetStatus) {
    TRACY_FUNC(scePhotoReviewDialogGetStatus);
    return UNIMPLEMENTED();
}

EXPORT(int, scePhotoReviewDialogInit) {
    TRACY_FUNC(scePhotoReviewDialogInit);
    return UNIMPLEMENTED();
}

EXPORT(int, scePhotoReviewDialogTerm) {
    TRACY_FUNC(scePhotoReviewDialogTerm);
    return UNIMPLEMENTED();
}

EXPORT(int, scePspSaveDataDialogContinue) {
    TRACY_FUNC(scePspSaveDataDialogContinue);
    return UNIMPLEMENTED();
}

EXPORT(int, scePspSaveDataDialogGetResult) {
    TRACY_FUNC(scePspSaveDataDialogGetResult);
    return UNIMPLEMENTED();
}

EXPORT(int, scePspSaveDataDialogInit) {
    TRACY_FUNC(scePspSaveDataDialogInit);
    return UNIMPLEMENTED();
}

EXPORT(int, scePspSaveDataDialogTerm) {
    TRACY_FUNC(scePspSaveDataDialogTerm);
    return UNIMPLEMENTED();
}

EXPORT(int, sceRemoteOSKDialogAbort) {
    TRACY_FUNC(sceRemoteOSKDialogAbort);
    return UNIMPLEMENTED();
}

EXPORT(int, sceRemoteOSKDialogGetResult) {
    TRACY_FUNC(sceRemoteOSKDialogGetResult);
    return UNIMPLEMENTED();
}

EXPORT(int, sceRemoteOSKDialogGetStatus) {
    TRACY_FUNC(sceRemoteOSKDialogGetStatus);
    return UNIMPLEMENTED();
}

EXPORT(int, sceRemoteOSKDialogInit) {
    TRACY_FUNC(sceRemoteOSKDialogInit);
    return UNIMPLEMENTED();
}

EXPORT(int, sceRemoteOSKDialogTerm) {
    TRACY_FUNC(sceRemoteOSKDialogTerm);
    return UNIMPLEMENTED();
}

EXPORT(int, sceSaveDataDialogAbort) {
    TRACY_FUNC(sceSaveDataDialogAbort);
    if (emuenv.common_dialog.type != SAVEDATA_DIALOG) {
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_IN_USE);
    }

    std::lock_guard<std::recursive_mutex> lock(emuenv.common_dialog.mutex);
    emuenv.common_dialog.savedata.bar_percent = 0;
    emuenv.common_dialog.status = SCE_COMMON_DIALOG_STATUS_FINISHED;
    emuenv.common_dialog.savedata.button_id = SCE_SAVEDATA_DIALOG_BUTTON_ID_INVALID;
    emuenv.common_dialog.result = SCE_COMMON_DIALOG_RESULT_ABORTED;
    emuenv.common_dialog.type = NO_DIALOG;
    return 0;
}

static void initialize_savedata_vectors(EmuEnvState &emuenv, unsigned int size) {
    emuenv.common_dialog.savedata.icon_texture.resize(size);
    emuenv.common_dialog.savedata.slot_info.resize(size);
    emuenv.common_dialog.savedata.title.resize(size);
    emuenv.common_dialog.savedata.subtitle.resize(size);
    emuenv.common_dialog.savedata.details.resize(size);
    emuenv.common_dialog.savedata.has_date.resize(size);
    emuenv.common_dialog.savedata.date.resize(size);
    emuenv.common_dialog.savedata.icon_buffer.resize(size);
    emuenv.common_dialog.savedata.slot_id.resize(size);
    emuenv.common_dialog.savedata.list_empty_param.resize(size);
}

// The slot the guest just named is the one about to be used: grow the vectors rather than drop it
static bool ensure_slot_index(EmuEnvState &emuenv, const char *export_name) {
    const auto index = emuenv.common_dialog.savedata.selected_save;
    if (index < emuenv.common_dialog.savedata.slot_id.size()
        && index < emuenv.common_dialog.savedata.list_empty_param.size())
        return true;

    if (index >= SCE_SAVEDATA_DIALOG_SLOTLIST_MAXSIZE) {
        LOG_ERROR("{}: selected slot {} exceeds the maximum slot list size", export_name, index);
        return false;
    }

    LOG_WARN("{}: selected slot {} is past the {} slot(s) this dialog was initialised with; resizing",
        export_name, index, emuenv.common_dialog.savedata.slot_id.size());
    initialize_savedata_vectors(emuenv, index + 1);
    return true;
}

static void check_save_file(const uint32_t index, EmuEnvState &emuenv, IOState &io, const MemState &mem, const char *export_name) {
    emuenv.common_dialog.savedata.title[index].clear();
    emuenv.common_dialog.savedata.subtitle[index].clear();
    emuenv.common_dialog.savedata.details[index].clear();
    emuenv.common_dialog.savedata.icon_texture[index] = {};
    emuenv.common_dialog.savedata.has_date[index] = false;
    emuenv.common_dialog.savedata.slot_info[index].isExist = 0;
    auto &icon_buf_tmp = emuenv.common_dialog.savedata.icon_buffer[index];
    icon_buf_tmp.clear();

    SceAppUtilSaveDataSlotParam slot_param{};
    const auto slot_id = emuenv.common_dialog.savedata.slot_id[index];
    const auto slot_result = slot_id < SCE_APPUTIL_SAVEDATA_SLOT_MAX
        ? read_savedata_slot(emuenv, slot_id, slot_param, export_name, &io)
        : SaveDataSlotReadResult::NotFound;
    if (slot_result == SaveDataSlotReadResult::Error) {
        LOG_ERROR("{}: failed to read save slot {}", export_name, emuenv.common_dialog.savedata.slot_id[index]);
        return;
    }
    if (slot_result == SaveDataSlotReadResult::NotFound) {
        auto empty_param = emuenv.common_dialog.savedata.list_empty_param[index];
        if (empty_param) {
            emuenv.common_dialog.savedata.title[index] = empty_param->title ? empty_param->title.get(mem) : lang::get(lang::str::new_saved_data);
            const char *iconPath = empty_param->iconPath.get(mem);
            SceUChar8 *iconBuf = empty_param->iconBuf.cast<SceUChar8>().get(mem);
            const auto iconBufSize = empty_param->iconBufSize;
            if (iconPath && (std::strlen(iconPath) > 0)) {
                read_file_to_buffer(io, iconPath, emuenv.vita_fs_path, icon_buf_tmp, export_name);
            } else if (iconBuf && (iconBufSize > 0)) {
                icon_buf_tmp.insert(icon_buf_tmp.end(), iconBuf, iconBuf + iconBufSize);
            }
        }
    } else {
        emuenv.common_dialog.savedata.slot_info[index].isExist = 1;
        emuenv.common_dialog.savedata.title[index].assign(slot_param.title, std::find(std::begin(slot_param.title), std::end(slot_param.title), '\0'));
        emuenv.common_dialog.savedata.subtitle[index].assign(slot_param.subTitle, std::find(std::begin(slot_param.subTitle), std::end(slot_param.subTitle), '\0'));
        emuenv.common_dialog.savedata.details[index].assign(slot_param.detail, std::find(std::begin(slot_param.detail), std::end(slot_param.detail), '\0'));
        emuenv.common_dialog.savedata.date[index] = slot_param.modifiedTime;
        emuenv.common_dialog.savedata.has_date[index] = true;
        const std::string icon_path(slot_param.iconPath, std::find(std::begin(slot_param.iconPath), std::end(slot_param.iconPath), '\0'));
        if (!icon_path.empty())
            read_file_to_buffer(io, icon_path.c_str(), emuenv.vita_fs_path, icon_buf_tmp, export_name);
    }
}

static void handle_user_message(SceSaveDataDialogUserMessageParam *user_message, EmuEnvState &emuenv) {
    switch (user_message->buttonType) {
    case SCE_SAVEDATA_DIALOG_BUTTON_TYPE_OK:
        emuenv.common_dialog.savedata.btn_num = 1;
        emuenv.common_dialog.savedata.btn[0] = lang::get(lang::str::ok);
        emuenv.common_dialog.savedata.btn_val[0] = SCE_SAVEDATA_DIALOG_BUTTON_ID_OK;
        break;
    case SCE_SAVEDATA_DIALOG_BUTTON_TYPE_YESNO:
        emuenv.common_dialog.savedata.btn_num = 2;
        emuenv.common_dialog.savedata.btn[0] = lang::get(lang::str::no);
        emuenv.common_dialog.savedata.btn_val[0] = SCE_SAVEDATA_DIALOG_BUTTON_ID_NO;
        emuenv.common_dialog.savedata.btn[1] = lang::get(lang::str::yes);
        emuenv.common_dialog.savedata.btn_val[1] = SCE_SAVEDATA_DIALOG_BUTTON_ID_YES;
        break;
    case SCE_SAVEDATA_DIALOG_BUTTON_TYPE_NONE:
        emuenv.common_dialog.savedata.btn_num = 0;
        emuenv.common_dialog.savedata.btn_val[0] = SCE_SAVEDATA_DIALOG_BUTTON_ID_INVALID;
        break;
    }
}

static void handle_sys_message(SceSaveDataDialogSystemMessageParam *sys_message, EmuEnvState &emuenv) {
    switch (sys_message->sysMsgType) {
    case SCE_SAVEDATA_DIALOG_SYSMSG_TYPE_NODATA:
        emuenv.common_dialog.savedata.msg = lang::get(lang::str::no_saved_data);
        emuenv.common_dialog.savedata.btn_num = 1;
        emuenv.common_dialog.savedata.btn[0] = lang::get(lang::str::ok);
        emuenv.common_dialog.savedata.btn_val[0] = SCE_SAVEDATA_DIALOG_BUTTON_ID_OK;
        break;
    case SCE_SAVEDATA_DIALOG_SYSMSG_TYPE_CONFIRM:
        switch (emuenv.common_dialog.savedata.display_type) {
        case SCE_SAVEDATA_DIALOG_TYPE_SAVE:
            emuenv.common_dialog.savedata.msg = lang::get(lang::str::save_the_data);
            break;
        case SCE_SAVEDATA_DIALOG_TYPE_LOAD:
            emuenv.common_dialog.savedata.msg = lang::get(lang::str::load_saved_data);
            break;
        case SCE_SAVEDATA_DIALOG_TYPE_DELETE:
            emuenv.common_dialog.savedata.msg = lang::get(lang::str::delete_saved_data);
            break;
        }
        emuenv.common_dialog.savedata.btn_num = 2;
        emuenv.common_dialog.savedata.btn[0] = lang::get(lang::str::no);
        emuenv.common_dialog.savedata.btn_val[0] = SCE_SAVEDATA_DIALOG_BUTTON_ID_NO;
        emuenv.common_dialog.savedata.btn[1] = lang::get(lang::str::yes);
        emuenv.common_dialog.savedata.btn_val[1] = SCE_SAVEDATA_DIALOG_BUTTON_ID_YES;
        break;
    case SCE_SAVEDATA_DIALOG_SYSMSG_TYPE_OVERWRITE:
        emuenv.common_dialog.savedata.msg = lang::get(lang::str::overwrite_saved_data);
        emuenv.common_dialog.savedata.btn_num = 2;
        emuenv.common_dialog.savedata.btn[0] = lang::get(lang::str::no);
        emuenv.common_dialog.savedata.btn_val[0] = SCE_SAVEDATA_DIALOG_BUTTON_ID_NO;
        emuenv.common_dialog.savedata.btn[1] = lang::get(lang::str::yes);
        emuenv.common_dialog.savedata.btn_val[1] = SCE_SAVEDATA_DIALOG_BUTTON_ID_YES;
        break;
    case SCE_SAVEDATA_DIALOG_SYSMSG_TYPE_NOSPACE:
        emuenv.common_dialog.savedata.msg = fmt::format(fmt::runtime(lang::get(lang::str::not_free_space)), "8000 KB");
        emuenv.common_dialog.savedata.btn_num = 0;
        break;
    case SCE_SAVEDATA_DIALOG_SYSMSG_TYPE_PROGRESS:
        emuenv.common_dialog.savedata.btn_num = 0;
        switch (emuenv.common_dialog.savedata.display_type) {
        case SCE_SAVEDATA_DIALOG_TYPE_SAVE:
            emuenv.common_dialog.savedata.msg = lang::get(lang::str::warning_saving);
            break;
        case SCE_SAVEDATA_DIALOG_TYPE_LOAD:
            emuenv.common_dialog.savedata.msg = lang::get(lang::str::loading);
            break;
        case SCE_SAVEDATA_DIALOG_TYPE_DELETE:
            emuenv.common_dialog.savedata.msg = lang::get(lang::str::please_wait);
            break;
        }
        break;
    case SCE_SAVEDATA_DIALOG_SYSMSG_TYPE_FINISHED:
        switch (emuenv.common_dialog.savedata.display_type) {
        case SCE_SAVEDATA_DIALOG_TYPE_SAVE:
            emuenv.common_dialog.savedata.msg = lang::get(lang::str::saving_complete);
            break;
        case SCE_SAVEDATA_DIALOG_TYPE_LOAD:
            emuenv.common_dialog.savedata.msg = lang::get(lang::str::load_complete);
            break;
        case SCE_SAVEDATA_DIALOG_TYPE_DELETE:
            emuenv.common_dialog.savedata.msg = lang::get(lang::str::deletion_complete);
            break;
        }
        emuenv.common_dialog.savedata.btn_num = 1;
        emuenv.common_dialog.savedata.btn[0] = lang::get(lang::str::ok);
        emuenv.common_dialog.savedata.btn_val[0] = SCE_SAVEDATA_DIALOG_BUTTON_ID_OK;
        break;
    case SCE_SAVEDATA_DIALOG_SYSMSG_TYPE_CONFIRM_CANCEL:
        switch (emuenv.common_dialog.savedata.display_type) {
        case SCE_SAVEDATA_DIALOG_TYPE_SAVE:
            emuenv.common_dialog.savedata.msg = lang::get(lang::str::cancel_saving);
            break;
        case SCE_SAVEDATA_DIALOG_TYPE_LOAD:
            emuenv.common_dialog.savedata.msg = lang::get(lang::str::cancel_loading);
            break;
        case SCE_SAVEDATA_DIALOG_TYPE_DELETE:
            emuenv.common_dialog.savedata.msg = lang::get(lang::str::cancel_deleting);
            break;
        }
        emuenv.common_dialog.savedata.btn_num = 2;
        emuenv.common_dialog.savedata.btn[0] = lang::get(lang::str::no);
        emuenv.common_dialog.savedata.btn_val[0] = SCE_SAVEDATA_DIALOG_BUTTON_ID_NO;
        emuenv.common_dialog.savedata.btn[1] = lang::get(lang::str::yes);
        emuenv.common_dialog.savedata.btn_val[1] = SCE_SAVEDATA_DIALOG_BUTTON_ID_YES;
        break;
    case SCE_SAVEDATA_DIALOG_SYSMSG_TYPE_FILE_CORRUPTED:
        emuenv.common_dialog.savedata.msg = lang::get(lang::str::file_corrupted);
        emuenv.common_dialog.savedata.btn_num = 1;
        emuenv.common_dialog.savedata.btn[0] = lang::get(lang::str::ok);
        emuenv.common_dialog.savedata.btn_val[0] = SCE_SAVEDATA_DIALOG_BUTTON_ID_OK;
        break;
    case SCE_SAVEDATA_DIALOG_SYSMSG_TYPE_NOSPACE_CONTINUABLE:
        emuenv.common_dialog.savedata.msg = fmt::format(fmt::runtime(lang::get(lang::str::could_not_save_dialog)), "8000 KB");
        emuenv.common_dialog.savedata.btn_num = 1;
        emuenv.common_dialog.savedata.btn[0] = lang::get(lang::str::ok);
        emuenv.common_dialog.savedata.btn_val[0] = SCE_SAVEDATA_DIALOG_BUTTON_TYPE_OK;
        break;
    case SCE_SAVEDATE_DIALOG_SYSMSG_TYPE_NODATA_IMPORT:
        emuenv.common_dialog.savedata.msg = "There is no saved data that can be used with this application.\n\
            If the saved data you want to use is on the memory card, select the \"import saved data\" icon on the LiveArea screen.";
        emuenv.common_dialog.savedata.btn_num = 1;
        emuenv.common_dialog.savedata.btn[0] = lang::get(lang::str::ok);
        emuenv.common_dialog.savedata.btn_val[0] = SCE_SAVEDATA_DIALOG_BUTTON_ID_OK;
        break;
    default: break;
    }
}

EXPORT(int, sceSaveDataDialogContinue, Ptr<const SceSaveDataDialogParam> p) {
    TRACY_FUNC(sceSaveDataDialogContinue, p.address());
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    MemState &mem = context->thread->cpu->mem;
    IOState &io = *context->io;
    if (!p) {
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NULL);
    }
    if (!p.valid(mem))
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_INVALID_ARGUMENT);
    const SceSaveDataDialogParam *param = p.get(mem);
    if (!param)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_INVALID_ARGUMENT);

    if (emuenv.common_dialog.type != SAVEDATA_DIALOG || emuenv.common_dialog.status != SCE_COMMON_DIALOG_STATUS_RUNNING) {
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_RUNNING);
    }

    if (emuenv.common_dialog.substatus != SCE_COMMON_DIALOG_STATUS_FINISHED) {
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_FINISHED);
    }

    std::lock_guard<std::recursive_mutex> lock(emuenv.common_dialog.mutex);
    emuenv.common_dialog.status = SCE_COMMON_DIALOG_STATUS_RUNNING;
    emuenv.common_dialog.substatus = SCE_COMMON_DIALOG_STATUS_RUNNING;
    emuenv.common_dialog.savedata.button_id = SCE_SAVEDATA_DIALOG_BUTTON_ID_INVALID;
    emuenv.common_dialog.savedata.has_progress_bar = false;

    SceSaveDataDialogListParam *list_param;
    SceSaveDataDialogUserMessageParam *user_message;
    SceSaveDataDialogSystemMessageParam *sys_message;
    SceSaveDataDialogErrorCodeParam *error_code;
    SceSaveDataDialogProgressBarParam *progress_bar;
    std::vector<SceAppUtilSaveDataSlot> slot_list;
    vfs::FileBuffer thumbnail_buffer;

    emuenv.common_dialog.savedata.mode = param->mode;
    emuenv.common_dialog.savedata.display_type = param->dispType == 0 ? emuenv.common_dialog.savedata.display_type : param->dispType;
    emuenv.common_dialog.savedata.userdata = param->userdata;

    switch (emuenv.common_dialog.savedata.mode) {
    default:
    case SCE_SAVEDATA_DIALOG_MODE_FIXED: {
        emuenv.common_dialog.savedata.mode_to_display = SCE_SAVEDATA_DIALOG_MODE_FIXED;
        const bool slot_valid = ensure_slot_index(emuenv, export_name);
        switch (param->mode) {
        case SCE_SAVEDATA_DIALOG_MODE_USER_MSG:
            user_message = param->userMsgParam.get(mem);
            emuenv.common_dialog.savedata.msg = reinterpret_cast<const char *>(user_message->msg.get(mem));
            if (slot_valid) {
                emuenv.common_dialog.savedata.slot_id[emuenv.common_dialog.savedata.selected_save] = user_message->targetSlot.id;
                emuenv.common_dialog.savedata.list_empty_param[emuenv.common_dialog.savedata.selected_save] = user_message->targetSlot.emptyParam.get(mem);
            }

            handle_user_message(user_message, emuenv);
            break;
        case SCE_SAVEDATA_DIALOG_MODE_SYSTEM_MSG:
            sys_message = param->sysMsgParam.get(mem);
            if (slot_valid) {
                emuenv.common_dialog.savedata.slot_id[emuenv.common_dialog.savedata.selected_save] = sys_message->targetSlot.id;
                emuenv.common_dialog.savedata.list_empty_param[emuenv.common_dialog.savedata.selected_save] = sys_message->targetSlot.emptyParam.get(mem);
            }

            handle_sys_message(sys_message, emuenv);
            break;
        case SCE_SAVEDATA_DIALOG_MODE_ERROR_CODE:
            error_code = param->errorCodeParam.get(mem);
            if (slot_valid) {
                emuenv.common_dialog.savedata.slot_id[emuenv.common_dialog.savedata.selected_save] = error_code->targetSlot.id;
                emuenv.common_dialog.savedata.list_empty_param[emuenv.common_dialog.savedata.selected_save] = error_code->targetSlot.emptyParam.get(mem);
            }

            emuenv.common_dialog.savedata.btn_num = 1;
            emuenv.common_dialog.savedata.btn[0] = lang::get(lang::str::ok);
            emuenv.common_dialog.savedata.btn_val[0] = SCE_SAVEDATA_DIALOG_BUTTON_ID_OK;
            switch (emuenv.common_dialog.savedata.display_type) {
            case SCE_SAVEDATA_DIALOG_TYPE_SAVE:
                emuenv.common_dialog.savedata.msg = fmt::format("{}\n({})", lang::get(lang::str::could_not_save), log_hex(error_code->errorCode));
                break;
            case SCE_SAVEDATA_DIALOG_TYPE_LOAD:
                emuenv.common_dialog.savedata.msg = fmt::format("{}\n({})", lang::get(lang::str::could_not_load), log_hex(error_code->errorCode));
                break;
            case SCE_SAVEDATA_DIALOG_TYPE_DELETE:
                emuenv.common_dialog.savedata.msg = fmt::format("An error has occurred while deleting.\n({})", log_hex(error_code->errorCode));
                break;
            }
            break;
        case SCE_SAVEDATA_DIALOG_MODE_PROGRESS_BAR:
            emuenv.common_dialog.savedata.btn_num = 0;
            progress_bar = param->progressBarParam.get(mem);
            emuenv.common_dialog.savedata.has_progress_bar = true;
            if (slot_valid) {
                emuenv.common_dialog.savedata.slot_id[emuenv.common_dialog.savedata.selected_save] = progress_bar->targetSlot.id;
                emuenv.common_dialog.savedata.list_empty_param[emuenv.common_dialog.savedata.selected_save] = progress_bar->targetSlot.emptyParam.get(mem);
            }
            if (progress_bar->msg) {
                emuenv.common_dialog.savedata.msg = progress_bar->msg.cast<char>().get(mem);
            } else {
                switch (progress_bar->sysMsgParam.sysMsgType) {
                case SCE_SAVEDATA_DIALOG_SYSMSG_TYPE_PROGRESS:
                    switch (emuenv.common_dialog.savedata.display_type) {
                    case SCE_SAVEDATA_DIALOG_TYPE_SAVE:
                        emuenv.common_dialog.savedata.msg = lang::get(lang::str::saving);
                        break;
                    case SCE_SAVEDATA_DIALOG_TYPE_LOAD:
                        emuenv.common_dialog.savedata.msg = lang::get(lang::str::loading);
                        break;
                    case SCE_SAVEDATA_DIALOG_TYPE_DELETE:
                        emuenv.common_dialog.savedata.msg = lang::get(lang::str::please_wait);
                        break;
                    }
                    break;
                default:
                    LOG_ERROR("Attempt to continue savedata progress dialog with unknown system message type: {}", log_hex(progress_bar->sysMsgParam.sysMsgType));
                    break;
                }
            }
            break;
        default:
            LOG_ERROR("Attempt to continue savedata dialog with unknown mode: {}", log_hex(param->mode));
            break;
        }
        if (slot_valid)
            check_save_file(emuenv.common_dialog.savedata.selected_save, emuenv, io, mem, export_name);
        break;
    }
    case SCE_SAVEDATA_DIALOG_MODE_LIST:
        emuenv.common_dialog.savedata.mode_to_display = SCE_SAVEDATA_DIALOG_MODE_LIST;
        list_param = param->listParam.get(mem);
        if (list_param->slotListSize > 0) {
            emuenv.common_dialog.savedata.slot_list_size = std::min(list_param->slotListSize, emuenv.common_dialog.savedata.slot_list_size);
            slot_list.resize(emuenv.common_dialog.savedata.slot_list_size);
            for (std::uint32_t i = 0; i < emuenv.common_dialog.savedata.slot_list_size; i++) {
                slot_list[i] = list_param->slotList.get(mem)[i];
                emuenv.common_dialog.savedata.slot_id[i] = slot_list[i].id;
                // old Vita3K versions could create invalid save ID's of >256. If detected, clear and skip them instead of aborting
                if (slot_list[i].id >= SCE_APPUTIL_SAVEDATA_SLOT_MAX) {
                    emuenv.common_dialog.savedata.title[i].clear();
                    emuenv.common_dialog.savedata.slot_info[i].isExist = 0;
                    continue;
                }
                emuenv.common_dialog.savedata.list_empty_param[i] = slot_list[i].emptyParam.get(mem);
                check_save_file(i, emuenv, io, mem, export_name);
            }
        }
        break;
    }
    return 0;
}

EXPORT(int, sceSaveDataDialogFinish, Ptr<const SceSaveDataDialogFinishParam> finishParam) {
    TRACY_FUNC(sceSaveDataDialogFinish, finishParam.address());
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    const MemState &mem = context->thread->cpu->mem;
    if (!finishParam) {
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NULL);
    }
    if (!finishParam.valid(mem) || !finishParam.get(mem))
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_INVALID_ARGUMENT);

    if (emuenv.common_dialog.type != SAVEDATA_DIALOG || emuenv.common_dialog.status != SCE_COMMON_DIALOG_STATUS_RUNNING) {
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_RUNNING);
    }

    if (emuenv.common_dialog.substatus != SCE_COMMON_DIALOG_STATUS_FINISHED) {
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_FINISHED);
    }

    std::lock_guard<std::recursive_mutex> lock(emuenv.common_dialog.mutex);
    emuenv.common_dialog.savedata.bar_percent = 0;
    emuenv.common_dialog.substatus = SCE_COMMON_DIALOG_STATUS_RUNNING;
    emuenv.common_dialog.status = SCE_COMMON_DIALOG_STATUS_FINISHED;
    return 0;
}

EXPORT(SceInt32, sceSaveDataDialogGetResult, Ptr<SceSaveDataDialogResult> result) {
    TRACY_FUNC(sceSaveDataDialogGetResult, result.address());
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());

    if (emuenv.common_dialog.type != SAVEDATA_DIALOG)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_FINISHED);

    const MemState &mem = context->thread->cpu->mem;
    if (!result) {
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NULL);
    }
    if (!result.valid(mem))
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_INVALID_ARGUMENT);
    SceSaveDataDialogResult *result_data = result.get(mem);
    if (!result_data)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_INVALID_ARGUMENT);

    if (result_data->reserved[0] != 0) {
        return RET_ERROR(SCE_SAVEDATA_DIALOG_ERROR_PARAM);
    }

    if (emuenv.common_dialog.status == SCE_COMMON_DIALOG_STATUS_FINISHED || emuenv.common_dialog.substatus == SCE_COMMON_DIALOG_STATUS_FINISHED) {
        auto &save_dialog = emuenv.common_dialog.savedata;
        if (result_data->slotInfo && !result_data->slotInfo.valid(mem))
            return RET_ERROR(SCE_COMMON_DIALOG_ERROR_INVALID_ARGUMENT);
        auto result_slotinfo = result_data->slotInfo.get(mem);
        if (result_data->slotInfo && !result_slotinfo)
            return RET_ERROR(SCE_COMMON_DIALOG_ERROR_INVALID_ARGUMENT);

        result_data->mode = save_dialog.mode;
        result_data->result = emuenv.common_dialog.result;
        result_data->buttonId = save_dialog.button_id;

        const auto selected = save_dialog.selected_save;
        if (selected < save_dialog.slot_id.size()) {
            result_data->slotId = save_dialog.slot_id[selected];
        } else if (!save_dialog.slot_id.empty()) {
            LOG_ERROR("{}: selected slot {} is out of range for {} slot(s)", export_name, selected, save_dialog.slot_id.size());
        }
        if (result_data->slotInfo && selected < save_dialog.slot_info.size()) {
            result_slotinfo->isExist = save_dialog.slot_info[selected].isExist;
            if (result_slotinfo->isExist && result_slotinfo->slotParam && selected < save_dialog.slot_id.size()) {
                SceAppUtilSaveDataSlotParam slot_param{};
                const auto slot_result = read_savedata_slot(emuenv, save_dialog.slot_id[selected], slot_param, export_name, context->io);
                if (slot_result == SaveDataSlotReadResult::Error) {
                    LOG_ERROR("{}: failed to read save slot {}", export_name, save_dialog.slot_id[selected]);
                    return RET_ERROR(SCE_COMMON_DIALOG_ERROR_INVALID_ARGUMENT);
                }
                if (slot_result == SaveDataSlotReadResult::Found) {
                    if (!copy_to_guest(mem, result_slotinfo->slotParam.address(), &slot_param, sizeof(slot_param)))
                        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_INVALID_ARGUMENT);
                } else {
                    result_slotinfo->isExist = 0;
                }
            }
        }
        result_data->userdata = save_dialog.userdata;
        return 0;
    } else {
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_FINISHED);
    }
}

EXPORT(int, sceSaveDataDialogGetStatus) {
    TRACY_FUNC(sceSaveDataDialogGetStatus);
    if ((emuenv.common_dialog.type != SAVEDATA_DIALOG) || ((emuenv.common_dialog.status != SCE_COMMON_DIALOG_STATUS_RUNNING) && (emuenv.common_dialog.substatus != SCE_COMMON_DIALOG_STATUS_RUNNING)))
        return SCE_COMMON_DIALOG_STATUS_NONE;

    return emuenv.common_dialog.status;
}

EXPORT(int, sceSaveDataDialogGetSubStatus) {
    TRACY_FUNC(sceSaveDataDialogGetSubStatus);
    if (emuenv.common_dialog.type != SAVEDATA_DIALOG || emuenv.common_dialog.status != SCE_COMMON_DIALOG_STATUS_RUNNING) {
        return SCE_COMMON_DIALOG_STATUS_NONE;
    }
    return emuenv.common_dialog.substatus;
}

EXPORT(int, sceSaveDataDialogInit, Ptr<const SceSaveDataDialogParam> p) {
    TRACY_FUNC(sceSaveDataDialogInit, p.address());
    const auto context = get_process_io_context(emuenv, thread_id, export_name);
    if (!context)
        return RET_ERROR(context.error());
    MemState &mem = context->thread->cpu->mem;
    IOState &io = *context->io;
    if (!p) {
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NULL);
    }
    if (!p.valid(mem))
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_INVALID_ARGUMENT);
    const SceSaveDataDialogParam *param = p.get(mem);
    if (!param)
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_INVALID_ARGUMENT);

    if (emuenv.common_dialog.type != NO_DIALOG) {
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_BUSY);
    }

    std::lock_guard<std::recursive_mutex> lock(emuenv.common_dialog.mutex);

    emuenv.common_dialog.status = SCE_COMMON_DIALOG_STATUS_RUNNING;
    emuenv.common_dialog.substatus = SCE_COMMON_DIALOG_STATUS_RUNNING;

    SceSaveDataDialogFixedParam *fixed_param;
    SceSaveDataDialogListParam *list_param;
    SceSaveDataDialogUserMessageParam *user_message;
    SceSaveDataDialogSystemMessageParam *sys_message;
    SceSaveDataDialogProgressBarParam *progress_bar;
    std::vector<SceAppUtilSaveDataSlot> slot_list;

    emuenv.common_dialog.savedata = {};

    emuenv.common_dialog.savedata.mode = param->mode;
    emuenv.common_dialog.savedata.mode_to_display = param->mode;
    emuenv.common_dialog.savedata.display_type = param->dispType;
    emuenv.common_dialog.savedata.userdata = param->userdata;

    switch (param->mode) {
    case SCE_SAVEDATA_DIALOG_MODE_FIXED:
        fixed_param = param->fixedParam.get(mem);
        initialize_savedata_vectors(emuenv, 1);
        emuenv.common_dialog.savedata.list_empty_param[0] = fixed_param->targetSlot.emptyParam.get(mem);
        emuenv.common_dialog.savedata.slot_id[0] = fixed_param->targetSlot.id;
        check_save_file(0, emuenv, io, mem, export_name);
        emuenv.common_dialog.substatus = SCE_COMMON_DIALOG_STATUS_FINISHED;
        break;
    case SCE_SAVEDATA_DIALOG_MODE_LIST: {
        list_param = param->listParam.get(mem);
        const uint32_t slot_list_size = std::min(list_param->slotListSize, static_cast<uint32_t>(SCE_SAVEDATA_DIALOG_SLOTLIST_MAXSIZE));
        emuenv.common_dialog.savedata.slot_list_size = slot_list_size;
        emuenv.common_dialog.savedata.list_style = list_param->itemStyle;

        slot_list.resize(slot_list_size);
        initialize_savedata_vectors(emuenv, slot_list_size);

        if (list_param->listTitle) {
            emuenv.common_dialog.savedata.list_title = list_param->listTitle.cast<char>().get(mem);
        } else {
            switch (param->dispType) {
            case SCE_SAVEDATA_DIALOG_TYPE_SAVE:
                emuenv.common_dialog.savedata.list_title = lang::get(lang::str::save_title);
                break;
            case SCE_SAVEDATA_DIALOG_TYPE_LOAD:
                emuenv.common_dialog.savedata.list_title = lang::get(lang::str::load_title);
                break;
            case SCE_SAVEDATA_DIALOG_TYPE_DELETE:
                emuenv.common_dialog.savedata.list_title = lang::get(lang::str::delete_);
                break;
            }
        }

        // Old versions of Vita3K allowed save IDs of >256, and a fix stopped loading /any/ saves after finding /only one/ invalid ID.
        // Games that made saves of -1 weren't stopped before, but after the fix users seemingly had their saves "disappear"
        // since -1 = 0xFFFFFFFF > 256, thereby tripping the check.
        // Real hardware can never encounter this, so only *skip* invalid slots but *abort* if they are all invalid.
        const std::span slots(list_param->slotList.get(mem), slot_list_size);
        const bool all_ids_invalid = !slots.empty() && std::ranges::all_of(slots, [](const SceAppUtilSaveDataSlot &slot) {
            return slot.id >= SCE_APPUTIL_SAVEDATA_SLOT_MAX;
        });

        if (all_ids_invalid) {
            // Hardware finishes the sub status with this error and slot id -1
            emuenv.common_dialog.savedata.slot_id[0] = 0xFFFFFFFF;
            emuenv.common_dialog.result = (SceCommonDialogResult)SCE_SAVEDATA_DIALOG_ERROR_PARAM;
            emuenv.common_dialog.substatus = SCE_COMMON_DIALOG_STATUS_FINISHED;
            break;
        }

        for (SceUInt i = 0; i < slot_list_size; i++) {
            slot_list[i] = list_param->slotList.get(mem)[i];
            emuenv.common_dialog.savedata.slot_id[i] = slot_list[i].id;
            if (slot_list[i].id >= SCE_APPUTIL_SAVEDATA_SLOT_MAX) // same skip as above
                continue;
            emuenv.common_dialog.savedata.list_empty_param[i] = slot_list[i].emptyParam.get(mem);
            check_save_file(i, emuenv, io, mem, export_name);
        }

        break;
    }
    case SCE_SAVEDATA_DIALOG_MODE_USER_MSG:
        user_message = param->userMsgParam.get(mem);
        initialize_savedata_vectors(emuenv, 1);
        emuenv.common_dialog.savedata.slot_id[0] = user_message->targetSlot.id;
        emuenv.common_dialog.savedata.mode_to_display = SCE_SAVEDATA_DIALOG_MODE_FIXED;
        emuenv.common_dialog.savedata.msg = reinterpret_cast<const char *>(user_message->msg.get(mem));
        emuenv.common_dialog.savedata.list_empty_param[0] = user_message->targetSlot.emptyParam.get(mem);
        check_save_file(0, emuenv, io, mem, export_name);

        handle_user_message(user_message, emuenv);
        break;
    case SCE_SAVEDATA_DIALOG_MODE_SYSTEM_MSG:
        sys_message = param->sysMsgParam.get(mem);
        initialize_savedata_vectors(emuenv, 1);
        if (param->dispType == 0) {
            emuenv.common_dialog.savedata.slot_id[0] = static_cast<SceAppUtilSaveDataSlotId>(-1);
            emuenv.common_dialog.result = static_cast<SceCommonDialogResult>(SCE_SAVEDATA_DIALOG_ERROR_PARAM);
            // substatus stays RUNNING so GetStatus reports FINISHED, as after sceSaveDataDialogFinish
            emuenv.common_dialog.status = SCE_COMMON_DIALOG_STATUS_FINISHED;
            break;
        }
        emuenv.common_dialog.savedata.slot_id[0] = sys_message->targetSlot.id;
        emuenv.common_dialog.savedata.mode_to_display = SCE_SAVEDATA_DIALOG_MODE_FIXED;
        emuenv.common_dialog.savedata.list_empty_param[0] = sys_message->targetSlot.emptyParam.get(mem);
        check_save_file(0, emuenv, io, mem, export_name);

        handle_sys_message(sys_message, emuenv);
        break;
    case SCE_SAVEDATA_DIALOG_MODE_PROGRESS_BAR:
        progress_bar = param->progressBarParam.get(mem);
        initialize_savedata_vectors(emuenv, 1);
        emuenv.common_dialog.savedata.btn_num = 0;
        emuenv.common_dialog.savedata.slot_id[0] = progress_bar->targetSlot.id;
        emuenv.common_dialog.savedata.has_progress_bar = true;
        emuenv.common_dialog.savedata.list_empty_param[0] = progress_bar->targetSlot.emptyParam.get(mem);
        check_save_file(0, emuenv, io, mem, export_name);

        if (progress_bar->msg.get(mem) != nullptr) {
            emuenv.common_dialog.savedata.msg = reinterpret_cast<const char *>(progress_bar->msg.get(mem));
        } else {
            switch (progress_bar->sysMsgParam.sysMsgType) {
            case SCE_SAVEDATA_DIALOG_SYSMSG_TYPE_PROGRESS:
                switch (emuenv.common_dialog.savedata.display_type) {
                case SCE_SAVEDATA_DIALOG_TYPE_SAVE:
                    emuenv.common_dialog.savedata.msg = lang::get(lang::str::saving);
                    break;
                case SCE_SAVEDATA_DIALOG_TYPE_LOAD:
                    emuenv.common_dialog.savedata.msg = lang::get(lang::str::loading);
                    break;
                case SCE_SAVEDATA_DIALOG_TYPE_DELETE:
                    emuenv.common_dialog.savedata.msg = lang::get(lang::str::please_wait);
                    break;
                }
                break;
            default:
                LOG_ERROR("Attempt to continue savedata progress dialog with unknown system message type: {}", log_hex(progress_bar->sysMsgParam.sysMsgType));
                break;
            }
        }
        break;
    default:
        LOG_ERROR("Attempt to initialize savedata dialog with unknown mode: {}", log_hex(param->mode));
        break;
    }
    emuenv.common_dialog.type = SAVEDATA_DIALOG;
    return 0;
}

EXPORT(int, sceSaveDataDialogProgressBarInc, SceSaveDataDialogProgressBarTarget target, SceUInt32 delta) {
    TRACY_FUNC(sceSaveDataDialogProgressBarInc, target, delta);
    if (emuenv.common_dialog.savedata.mode != SCE_SAVEDATA_DIALOG_MODE_PROGRESS_BAR) {
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_SUPPORTED);
    }

    if (emuenv.common_dialog.status != SCE_COMMON_DIALOG_STATUS_RUNNING && emuenv.common_dialog.substatus != SCE_COMMON_DIALOG_STATUS_RUNNING) {
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_RUNNING);
    }

    std::lock_guard<std::recursive_mutex> lock(emuenv.common_dialog.mutex);
    emuenv.common_dialog.savedata.bar_percent += delta;
    if (emuenv.common_dialog.savedata.bar_percent >= 100) {
        emuenv.common_dialog.savedata.bar_percent = 100;
    }
    return 0;
}

EXPORT(int, sceSaveDataDialogProgressBarSetValue, SceSaveDataDialogProgressBarTarget target, SceUInt32 rate) {
    TRACY_FUNC(sceSaveDataDialogProgressBarSetValue, target, rate);
    if (emuenv.common_dialog.savedata.mode != SCE_SAVEDATA_DIALOG_MODE_PROGRESS_BAR) {
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_SUPPORTED);
    }

    if (emuenv.common_dialog.status != SCE_COMMON_DIALOG_STATUS_RUNNING && emuenv.common_dialog.substatus != SCE_COMMON_DIALOG_STATUS_RUNNING) {
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_RUNNING);
    }

    std::lock_guard<std::recursive_mutex> lock(emuenv.common_dialog.mutex);
    emuenv.common_dialog.savedata.bar_percent = rate;
    if (emuenv.common_dialog.savedata.bar_percent >= 100) {
        emuenv.common_dialog.savedata.bar_percent = 100;
    }
    return 0;
}

EXPORT(int, sceSaveDataDialogSubClose) {
    TRACY_FUNC(sceSaveDataDialogSubClose);
    if (emuenv.common_dialog.substatus != SCE_COMMON_DIALOG_STATUS_RUNNING) {
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_RUNNING);
    }

    std::lock_guard<std::recursive_mutex> lock(emuenv.common_dialog.mutex);
    emuenv.common_dialog.substatus = SCE_COMMON_DIALOG_STATUS_FINISHED;
    emuenv.common_dialog.result = SCE_COMMON_DIALOG_RESULT_OK;
    emuenv.common_dialog.savedata.button_id = SCE_SAVEDATA_DIALOG_BUTTON_ID_INVALID;
    return 0;
}

EXPORT(int, sceSaveDataDialogTerm) {
    TRACY_FUNC(sceSaveDataDialogTerm);
    if (emuenv.common_dialog.type != SAVEDATA_DIALOG) {
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_IN_USE);
    }

    if (emuenv.common_dialog.status != SCE_COMMON_DIALOG_STATUS_FINISHED) {
        return RET_ERROR(SCE_COMMON_DIALOG_ERROR_NOT_FINISHED);
    }

    std::lock_guard<std::recursive_mutex> lock(emuenv.common_dialog.mutex);
    emuenv.common_dialog.savedata.bar_percent = 0;
    emuenv.common_dialog.status = SCE_COMMON_DIALOG_STATUS_NONE;
    emuenv.common_dialog.type = NO_DIALOG;
    return 0;
}

EXPORT(int, sceStoreCheckoutDialogAbort) {
    TRACY_FUNC(sceStoreCheckoutDialogAbort);
    return UNIMPLEMENTED();
}

EXPORT(int, sceStoreCheckoutDialogGetResult) {
    TRACY_FUNC(sceStoreCheckoutDialogGetResult);
    return UNIMPLEMENTED();
}

EXPORT(int, sceStoreCheckoutDialogGetStatus) {
    TRACY_FUNC(sceStoreCheckoutDialogGetStatus);
    return UNIMPLEMENTED();
}

EXPORT(int, sceStoreCheckoutDialogInit) {
    TRACY_FUNC(sceStoreCheckoutDialogInit);
    return UNIMPLEMENTED();
}

EXPORT(int, sceStoreCheckoutDialogTerm) {
    TRACY_FUNC(sceStoreCheckoutDialogTerm);
    return UNIMPLEMENTED();
}

EXPORT(int, sceTwDialogAbort) {
    TRACY_FUNC(sceTwDialogAbort);
    return UNIMPLEMENTED();
}

EXPORT(int, sceTwDialogGetResult) {
    TRACY_FUNC(sceTwDialogGetResult);
    return UNIMPLEMENTED();
}

EXPORT(int, sceTwDialogGetStatus) {
    TRACY_FUNC(sceTwDialogGetStatus);
    return UNIMPLEMENTED();
}

EXPORT(int, sceTwDialogInit) {
    TRACY_FUNC(sceTwDialogInit);
    return UNIMPLEMENTED();
}

EXPORT(int, sceTwDialogTerm) {
    TRACY_FUNC(sceTwDialogTerm);
    return UNIMPLEMENTED();
}

EXPORT(int, sceTwLoginDialogAbort) {
    TRACY_FUNC(sceTwLoginDialogAbort);
    return UNIMPLEMENTED();
}

EXPORT(int, sceTwLoginDialogGetResult) {
    TRACY_FUNC(sceTwLoginDialogGetResult);
    return UNIMPLEMENTED();
}

EXPORT(int, sceTwLoginDialogGetStatus) {
    TRACY_FUNC(sceTwLoginDialogGetStatus);
    return UNIMPLEMENTED();
}

EXPORT(int, sceTwLoginDialogTerm) {
    TRACY_FUNC(sceTwLoginDialogTerm);
    return UNIMPLEMENTED();
}

EXPORT(int, sceVideoImportDialogAbort) {
    TRACY_FUNC(sceVideoImportDialogAbort);
    return UNIMPLEMENTED();
}

EXPORT(int, sceVideoImportDialogGetResult) {
    TRACY_FUNC(sceVideoImportDialogGetResult);
    return UNIMPLEMENTED();
}

EXPORT(int, sceVideoImportDialogGetStatus) {
    TRACY_FUNC(sceVideoImportDialogGetStatus);
    return UNIMPLEMENTED();
}

EXPORT(int, sceVideoImportDialogInit) {
    TRACY_FUNC(sceVideoImportDialogInit);
    return UNIMPLEMENTED();
}

EXPORT(int, sceVideoImportDialogTerm) {
    TRACY_FUNC(sceVideoImportDialogTerm);
    return UNIMPLEMENTED();
}
