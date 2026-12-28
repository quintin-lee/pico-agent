import type { Dispatch } from 'react';
import type { DesktopAction } from '../store/desktopState';

const MIN_WIDTH = 200;
const MAX_WIDTH = 420;

/**
 * Drag handle for the sidebar width; persists through the `ui/prefs` action
 * so the width survives reloads via desktopPrefs.
 */
export function SidebarResizer({
  width,
  dispatch,
}: {
  width: number;
  dispatch: Dispatch<DesktopAction>;
}) {
  return (
    <div
      className="ds-sidebar-resizer"
      role="separator"
      aria-orientation="vertical"
      aria-label="Resize sidebar"
      onMouseDown={(e) => {
        e.preventDefault();
        const startX = e.clientX;
        const startW = width;
        const onMove = (ev: MouseEvent) => {
          const next = Math.min(MAX_WIDTH, Math.max(MIN_WIDTH, startW + ev.clientX - startX));
          dispatch({ type: 'ui/prefs', patch: { sidebarWidth: next } });
        };
        const onUp = () => {
          window.removeEventListener('mousemove', onMove);
          window.removeEventListener('mouseup', onUp);
          document.body.style.cursor = '';
          document.body.style.userSelect = '';
        };
        document.body.style.cursor = 'col-resize';
        document.body.style.userSelect = 'none';
        window.addEventListener('mousemove', onMove);
        window.addEventListener('mouseup', onUp);
      }}
    />
  );
}