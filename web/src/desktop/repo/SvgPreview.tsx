import { useEffect, useMemo, useState } from 'react';

interface Props {
  path: string;
  /** Raw SVG text from the user's workspace. */
  content: string;
}

/**
 * SVG workspace files can embed <script>, event-handler attributes and
 * external references. Inline injection (dangerouslySetInnerHTML) would run
 * that markup in the app origin, so the preview renders the file as an
 * <img src="data:image/svg+xml;..."> document instead: browsers load SVG
 * images in a restrictive mode with scripting and external fetches disabled,
 * which is the same guarantee a strict CSP img-src would give but without
 * relying on page-level policy.
 */
export function SvgPreview({ path, content }: Props) {
  const [zoom, setZoom] = useState(false);
  useEffect(() => {
    if (!zoom) return;
    const onKeyDown = (e: KeyboardEvent) => {
      if (e.key === 'Escape') setZoom(false);
    };
    window.addEventListener('keydown', onKeyDown);
    return () => window.removeEventListener('keydown', onKeyDown);
  }, [zoom]);
  const src = useMemo(() => {
    const bytes = new TextEncoder().encode(content);
    let bin = '';
    const CHUNK = 0x8000;
    for (let i = 0; i < bytes.length; i += CHUNK) {
      bin += String.fromCharCode(...bytes.subarray(i, i + CHUNK));
    }
    return `data:image/svg+xml;base64,${btoa(bin)}`;
  }, [content]);
  return (
    <div className="files-image-wrap">
      <img
        src={src}
        alt={path}
        className="files-image-thumb"
        onClick={() => setZoom(true)}
      />
      {zoom && (
        <div
          className="files-image-zoom"
          role="dialog"
          aria-label="SVG preview"
          tabIndex={-1}
          onClick={() => setZoom(false)}
        >
          <img src={src} alt={path} />
        </div>
      )}
    </div>
  );
}