package org.libsdl.app;

import android.content.Context;
import android.text.Editable;
import android.text.Selection;
import android.view.KeyEvent;
import android.view.View;

import org.vita3k.emulator.Emulator;
import org.vita3k.emulator.NativeLib;

public class VitaInputConnection extends SDLInputConnection {
    public VitaInputConnection(View targetView, boolean fullEditor) {
        super(targetView, fullEditor);
    }

    private boolean isNativeImeActive() {
        try {
            return NativeLib.INSTANCE.isImeActive();
        } catch (Throwable ignored) {
            return false;
        }
    }

    private Emulator getEmulator() {
        Context context = mEditText.getContext();
        return context instanceof Emulator ? (Emulator) context : null;
    }

    public void clearConnectionState() {
        Editable content = getEditable();
        if (content != null) {
            content.clear();
            removeComposingSpans(content);
        }
        mCommittedText = "";
    }

    private void submitFromKeyboard() {
        Emulator emulator = getEmulator();
        if (emulator != null) {
            emulator.completeImeFromKeyboard(mEditText);
        } else {
            try {
                if (NativeLib.INSTANCE.submitIme() != NativeLib.IME_SUBMIT_FAILED) {
                    clearConnectionState();
                }
            } catch (Throwable ignored) {
            }
        }
    }

    @Override
    public boolean performEditorAction(int actionCode) {
        if (isNativeImeActive()) {
            submitFromKeyboard();
            return true;
        }

        return super.performEditorAction(actionCode);
    }

    // SDL forwards backspace without updating its editor. Keep both the
    // text queried by the keyboard and SDL's next diff in sync.
    private int mirrorBackspace(int count, boolean codePoints) {
        Editable content = getEditable();
        if (content == null || content.length() == 0) {
            // The guest may already contain text when the connection opens.
            return count;
        }
        int anchor = Selection.getSelectionStart(content);
        int cursor = Selection.getSelectionEnd(content);
        int end = Math.min(anchor, cursor);
        if (end <= 0) {
            return 0;
        }

        int start = end;
        int remaining = count;
        int keys = 0;
        while (start > 0 && remaining > 0) {
            int cp = Character.codePointBefore(content, start);
            if (cp >= Character.MIN_SURROGATE && cp <= Character.MAX_SURROGATE) {
                // Reject the whole range before mutating either side.
                return 0;
            }
            int width = Character.charCount(cp);
            start -= width;
            remaining -= codePoints ? 1 : width;
            ++keys;
        }
        content.delete(start, end);
        if (start != content.length()) {
            // SDL edits at the end. Replay the changed suffix for a selection
            // or an interior caret instead of deleting the last character.
            updateText();
            return 0;
        }
        mCommittedText = content.toString();
        return keys + Math.max(0, remaining);
    }

    @Override
    public boolean deleteSurroundingText(int beforeLength, int afterLength) {
        if (beforeLength > 0 && afterLength == 0) {
            beforeLength = mirrorBackspace(beforeLength, false);
            if (beforeLength == 0) {
                return true;
            }
        }
        return super.deleteSurroundingText(beforeLength, afterLength);
    }

    @Override
    public boolean deleteSurroundingTextInCodePoints(int beforeLength, int afterLength) {
        if (beforeLength > 0 && afterLength == 0) {
            int keys = mirrorBackspace(beforeLength, true);
            return keys == 0 || super.deleteSurroundingText(keys, 0);
        }
        if (!super.deleteSurroundingTextInCodePoints(beforeLength, afterLength)) {
            return false;
        }
        updateText();
        return true;
    }

    private static boolean splitsSurrogatePair(Editable content, int index) {
        return index > 0 && index < content.length()
                && Character.isSurrogatePair(content.charAt(index - 1), content.charAt(index));
    }

    // DEL removes the selection, while deleteSurroundingText edits around it.
    private boolean deleteSelection() {
        Editable content = getEditable();
        if (content == null) {
            return false;
        }
        int anchor = Selection.getSelectionStart(content);
        int cursor = Selection.getSelectionEnd(content);
        if (anchor < 0 || cursor < 0 || anchor == cursor) {
            return false;
        }

        int start = Math.min(anchor, cursor);
        int end = Math.max(anchor, cursor);
        if (splitsSurrogatePair(content, start)) {
            --start;
        }
        if (splitsSurrogatePair(content, end)) {
            ++end;
        }
        content.delete(start, end);
        updateText();
        return true;
    }

    @Override
    public boolean sendKeyEvent(KeyEvent event) {
        int key = event.getKeyCode();
        if (key == KeyEvent.KEYCODE_DEL && event.getAction() == KeyEvent.ACTION_DOWN
                && (deleteSelection() || mirrorBackspace(1, true) == 0)) {
            return true;
        }
        if ((key == KeyEvent.KEYCODE_ENTER || key == KeyEvent.KEYCODE_NUMPAD_ENTER)
                && isNativeImeActive()) {
            // Do not also feed the key-down to SDL as a second Enter.
            if (event.getAction() == KeyEvent.ACTION_UP && !event.isCanceled()) {
                submitFromKeyboard();
            }
            return true;
        }

        return super.sendKeyEvent(event);
    }
}
