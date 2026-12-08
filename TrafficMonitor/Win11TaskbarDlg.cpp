#include "stdafx.h"
#include "Win11TaskbarDlg.h"
#include "WindowsSettingHelper.h"

void CWin11TaskbarDlg::AdjustTaskbarWndPos(bool force_adjust)
{
    if (!::IsWindow(m_hTaskbar) || m_rcTaskbar.IsRectEmpty())
        return;

    // Explorer may recreate these child windows while changing display modes.
    m_hNotify = ::FindWindowEx(m_hTaskbar, 0, L"TrayNotifyWnd", NULL);
    m_hStart = ::FindWindowEx(m_hTaskbar, nullptr, L"Start", NULL);
    m_rcNotify.SetRectEmpty();
    m_rcStart.SetRectEmpty();
    const bool has_notify = ::GetWindowRect(m_hNotify, m_rcNotify) && !m_rcNotify.IsRectEmpty();
    const bool has_start = ::GetWindowRect(m_hStart, m_rcStart) && !m_rcStart.IsRectEmpty();

    // Both shell rectangles are in screen coordinates; the monitor window
    // uses taskbar-relative coordinates (including on secondary displays).
    if (has_notify)
        m_rcNotify.OffsetRect(-m_rcTaskbar.left, -m_rcTaskbar.top);
    if (has_start)
        m_rcStart.OffsetRect(-m_rcTaskbar.left, -m_rcTaskbar.top);

    // Check actual window position, even if Explorer's layout is unchanged.
    CRect actual;
    bool displaced = false;
    if (!m_connot_insert_to_task_bar && ::GetWindowRect(GetSafeHwnd(), actual))
    {
        actual.OffsetRect(-m_rcTaskbar.left, -m_rcTaskbar.top);
        displaced = actual != m_rect;
    }
    if (!force_adjust && !displaced && m_rcTaskbar == m_last_taskbar_rect
        && m_rcNotify == m_last_notify_rect && m_rcStart == m_last_start_rect
        && m_window_width == m_rect.Width() && m_window_height == m_rect.Height())
        return;

    const bool center_align = CWindowsSettingHelper::IsTaskbarCenterAlign();
    const bool show_on_right = !theApp.m_taskbar_data.tbar_wnd_on_left || !center_align;
    if (!show_on_right && theApp.m_taskbar_data.tbar_wnd_snap && !has_start)
        return; // Start is not ready yet; retry on the next timer tick.

    CRect target(0, 0, m_window_width, m_window_height);
    if (show_on_right)
    {
        int notify_x_pos;
        if (has_notify)
            notify_x_pos = m_rcNotify.left;
        else if (m_is_secondary_display)
            notify_x_pos = m_rcTaskbar.Width() - DPI(88);
        else
            notify_x_pos = m_rcTaskbar.Width() - DPI(theApp.m_taskbar_data.taskbar_right_space_win11);

        target.MoveToX(notify_x_pos - target.Width() + 2);
        if (theApp.m_taskbar_data.avoid_overlap_with_widgets && CWindowsSettingHelper::IsTaskbarWidgetsBtnShown() && !center_align)
            target.MoveToX(target.left - DPI(theApp.m_taskbar_data.taskbar_left_space_win11));
    }
    else if (theApp.m_taskbar_data.tbar_wnd_snap)
    {
        target.MoveToX(m_rcStart.left - target.Width() - 2);
    }
    else
    {
        target.MoveToX(2 + (CWindowsSettingHelper::IsTaskbarWidgetsBtnShown() ? DPI(theApp.m_taskbar_data.taskbar_left_space_win11) : 0));
    }
    target.MoveToX(target.left + DPI(theApp.m_taskbar_data.window_offset_left));

    // Preserve the touch-taskbar alignment correction, falling back to the
    // taskbar height while Explorer is rebuilding its Start button.
    const int start_height = has_start ? m_rcStart.Height() : m_rcTaskbar.Height();
    target.MoveToY((start_height - target.Height()) / 2 + (m_rcTaskbar.Height() - start_height) + DPI(theApp.m_taskbar_data.window_offset_top));

    const bool needs_move = force_adjust || displaced || target != m_rect;
    m_rect = target;
    m_last_taskbar_rect = m_rcTaskbar;
    m_last_notify_rect = m_rcNotify;
    m_last_start_rect = m_rcStart;
    if (needs_move && !m_connot_insert_to_task_bar)
        MoveWindow(m_rect);
    // The base class handles screen-coordinate moves for non-embedded windows.
}

void CWin11TaskbarDlg::InitTaskbarWnd()
{
    m_hNotify = ::FindWindowEx(m_hTaskbar, 0, L"TrayNotifyWnd", NULL);
    m_hStart = ::FindWindowEx(m_hTaskbar, nullptr, L"Start", NULL);
    ::GetWindowRect(m_hNotify, m_rcNotify);
}

void CWin11TaskbarDlg::ResetTaskbarPos()
{
}

HWND CWin11TaskbarDlg::GetParentHwnd()
{
    return m_hTaskbar;
}

void CWin11TaskbarDlg::CheckTaskbarOnTopOrBottom()
{
    m_taskbar_on_top_or_bottom = true;
}
