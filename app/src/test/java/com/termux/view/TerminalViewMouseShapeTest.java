package com.termux.view;

import static org.junit.Assert.assertEquals;

import android.content.Context;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.PointerIcon;

import com.termux.terminal.GhosttyTerminal;

import org.junit.Test;
import org.junit.runner.RunWith;
import org.robolectric.RobolectricTestRunner;
import org.robolectric.RuntimeEnvironment;
import org.robolectric.annotation.Config;
import org.robolectric.annotation.Implementation;
import org.robolectric.annotation.Implements;
import org.robolectric.shadow.api.Shadow;
import org.robolectric.util.ReflectionHelpers;

@RunWith(RobolectricTestRunner.class)
@Config(sdk = 29)
public class TerminalViewMouseShapeTest {

    @Test
    public void mapsGhosttyPointerShapesToAndroidPointerIcons() {
        Context context = RuntimeEnvironment.getApplication();
        TerminalView terminalView = new TerminalView(context, null);

        assertPointerIcon(terminalView, GhosttyTerminal.MOUSE_SHAPE_POINTER,
            PointerIcon.TYPE_HAND);
        assertPointerIcon(terminalView, GhosttyTerminal.MOUSE_SHAPE_TEXT,
            PointerIcon.TYPE_TEXT);
        assertPointerIcon(terminalView, GhosttyTerminal.MOUSE_SHAPE_CROSSHAIR,
            PointerIcon.TYPE_CROSSHAIR);
        assertPointerIcon(terminalView, GhosttyTerminal.MOUSE_SHAPE_GRAB,
            PointerIcon.TYPE_GRAB);
        assertPointerIcon(terminalView, GhosttyTerminal.MOUSE_SHAPE_EW_RESIZE,
            PointerIcon.TYPE_HORIZONTAL_DOUBLE_ARROW);
    }

    @Test
    @Config(shadows = MouseTerminal.class)
    public void shiftWheelScrollsHistoryUnlessProgramCapturesShift() {
        TerminalView view = new TerminalView(RuntimeEnvironment.getApplication(), null);
        GhosttyTerminal terminal = Shadow.newInstanceOf(GhosttyTerminal.class);
        MouseTerminal mouse = Shadow.extract(terminal);
        ReflectionHelpers.setField(view, "mTerminal", terminal);
        MotionEvent event = MotionEvent.obtain(0, 0, MotionEvent.ACTION_SCROLL, 10, 20, KeyEvent.META_SHIFT_ON);
        event.setSource(InputDevice.SOURCE_MOUSE);
        try {
            view.doScroll(event, -3);
            assertEquals(-3, mouse.rows);
            assertEquals(0, mouse.reports);

            mouse.captureShift = true;
            view.doScroll(event, 2);
            assertEquals(-3, mouse.rows);
            assertEquals(2, mouse.reports);
        } finally {
            event.recycle();
        }
    }

    @Implements(GhosttyTerminal.class)
    public static class MouseTerminal {
        boolean captureShift;
        int rows, reports;

        @Implementation protected static void __staticInitializer__() {}
        @Implementation protected boolean isMouseTrackingActive() { return true; }
        @Implementation protected boolean capturesShiftMouse() { return captureShift; }
        @Implementation protected void scrollViewport(int delta) { rows += delta; }
        @Implementation protected boolean sendMouse(int action, int button, int modifiers,
            float x, float y, int width, int height, int cellWidth, int cellHeight) {
            assertEquals(GhosttyTerminal.MOD_SHIFT, modifiers);
            assertEquals(GhosttyTerminal.MOUSE_BUTTON_FIVE, button);
            reports++;
            return true;
        }
    }

    private static void assertPointerIcon(TerminalView terminalView,
                                          int ghosttyShape, int androidType) {
        terminalView.setMouseShape(ghosttyShape);

        assertEquals(ghosttyShape, terminalView.getMouseShapeForTest());
        assertEquals(androidType,
            TerminalView.getAndroidPointerIconType(ghosttyShape));
    }
}
