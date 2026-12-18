import { Component, type ReactNode } from 'react';

/** A screen that throws shows a message instead of a blank page; STOP stays usable. */
export class ErrorBoundary extends Component<{ children: ReactNode }, { error: Error | null }> {
  state = { error: null as Error | null };
  static getDerivedStateFromError(error: Error) {
    return { error };
  }
  render() {
    if (this.state.error) {
      return (
        <div className="card">
          <h2>This screen had a problem</h2>
          <p>Reload the page. If it happens again, note what you did and the text below.</p>
          <pre className="logbox">{String(this.state.error.stack ?? this.state.error)}</pre>
          <div className="btnrow">
            <button className="btn pri" onClick={() => location.reload()}>
              Reload
            </button>
          </div>
        </div>
      );
    }
    return this.props.children;
  }
}
