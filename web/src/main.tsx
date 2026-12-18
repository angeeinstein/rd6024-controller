import { StrictMode } from 'react';
import { createRoot } from 'react-dom/client';
import { App } from './App';
import { startLive } from './store/live';
import { initRoute } from './store/route';
import { initTheme } from './store/theme';
import './styles/global.css';

initTheme();
initRoute();
startLive();

createRoot(document.getElementById('root')!).render(
  <StrictMode>
    <App />
  </StrictMode>,
);
