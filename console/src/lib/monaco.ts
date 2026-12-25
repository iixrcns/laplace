import { loader } from '@monaco-editor/react';
import * as monaco from 'monaco-editor/editor/editor.api';
import 'monaco-editor/languages/definitions/sql/register';
import EditorWorker from 'monaco-editor/editor/editor.worker?worker';

// Bundle Monaco locally (no CDN) with only the editor core + SQL highlighting.
self.MonacoEnvironment = { getWorker: () => new EditorWorker() };
loader.config({ monaco });
