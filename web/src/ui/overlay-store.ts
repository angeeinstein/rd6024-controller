/* Dialogs, sheets and toasts, opened from anywhere (also from outside React). */
import { createContext, type ReactNode } from 'react';
import { create } from 'zustand';

export type Close = () => void;

interface Overlay {
  id: number;
  render: (close: Close) => ReactNode;
  close: Close;
}

export type ToastKind = 'info' | 'ok' | 'warn' | 'err' | 'alarm';

export interface Toast {
  id: number;
  text: string;
  kind: ToastKind;
}

interface OverlayStore {
  overlays: Overlay[];
  toasts: Toast[];
}

export const useOverlays = create<OverlayStore>(() => ({ overlays: [], toasts: [] }));

/** The id of the overlay a component is rendered in (null on a screen). */
export const OverlayId = createContext<number | null>(null);

let next = 1;
const dismissers = new Map<number, () => void>();

export function openOverlay(render: (close: Close) => ReactNode): Close {
  const id = next++;
  const close = () => {
    dismissers.delete(id);
    useOverlays.setState((s) => ({ overlays: s.overlays.filter((o) => o.id !== id) }));
  };
  useOverlays.setState((s) => ({ overlays: [...s.overlays, { id, render, close }] }));
  return close;
}

/** A dialog registers what Escape (or a tap beside it) does: close, or ask first. */
export function setDismisser(id: number, f: (() => void) | null): void {
  if (f) dismissers.set(id, f);
  else dismissers.delete(id);
}

/** Escape: dismisses the topmost overlay. */
export function dismissTop(): boolean {
  const o = useOverlays.getState().overlays;
  if (!o.length) return false;
  const top = o[o.length - 1];
  const d = dismissers.get(top.id);
  if (d) d();
  else top.close();
  return true;
}

const TOAST_MS: Record<ToastKind, number> = { info: 3000, ok: 3000, warn: 6000, err: 6000, alarm: 10000 };

export function toast(text: string, kind: ToastKind = 'info'): void {
  // the same sentence twice (a refusal answered by REST and also sent as an event) shows once
  if (useOverlays.getState().toasts.some((t) => t.text === text)) return;
  const id = next++;
  useOverlays.setState((s) => ({ toasts: [...s.toasts.slice(-3), { id, text, kind }] }));
  setTimeout(() => dismissToast(id), TOAST_MS[kind]);
}

export function dismissToast(id: number): void {
  useOverlays.setState((s) => ({ toasts: s.toasts.filter((t) => t.id !== id) }));
}
