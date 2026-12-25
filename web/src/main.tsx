import { StrictMode } from 'react';
import { createRoot } from 'react-dom/client';
import App from './App';
import { DesktopApp } from './desktop/shell/DesktopApp';
import { isTauri } from './platform';
import './styles/index.css';

createRoot(document.getElementById('root')!).render(
  <StrictMode>
    {isTauri() ? <DesktopApp /> : <App />}
  </StrictMode>,
);
