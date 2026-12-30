import { state } from './state'
import { flushSettingWrites } from './persistence'

// Include edits made while waiting, and stop a close or a folder change if a write fails.
async function flushPendingWrites(): Promise<void> {
  const previousFailure = state.lastSaveFailure
  while (true) {
    void flushSettingWrites()
    const pending = [state.configQueue, state.settingsQueue]
    await Promise.all(pending)
    if (pending[0] === state.configQueue && pending[1] === state.settingsQueue &&
        state.settingFlushTimer === undefined) break
  }
  if (state.lastSaveFailure && state.lastSaveFailure !== previousFailure) throw state.lastSaveFailure.error
}

export { flushPendingWrites }
