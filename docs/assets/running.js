// Machine running periods, as the page shows them.
//
// On some washers the "machine running" signal is the motor, which also turns
// briefly while the machine is loaded and unloaded. On those (config.js,
// MOTOR_SIGNAL_WASHERS) a signal shorter than MOTOR_MIN_RUN_MIN minutes is
// shown as stopped. Only the page does this: the database keeps every signal.
import * as api from './api.js';
import { MOTOR_SIGNAL_WASHERS, MOTOR_MIN_RUN_MIN } from './config.js';

const MIN_RUN_MS = MOTOR_MIN_RUN_MIN * 60000;

// "Machine 01", "Washer 1" -> 1
export const isMotorSignal = (device) =>
  device.kind === 'washer' && MOTOR_SIGNAL_WASHERS.includes(Number(device.name.match(/\d+/)?.[0]));

// Periods of one device, oldest first: short running ones become stopped, and
// neighbours with the same state become one period.
export function dropShortRuns(periods, now = Date.now()) {
  const out = [];
  for (const p of periods) {
    const ms = (p.ended_at ? Date.parse(p.ended_at) : now) - Date.parse(p.started_at);
    const state = p.state === 'running' && ms < MIN_RUN_MS ? 'stopped' : p.state;
    const prev = out[out.length - 1];
    if (prev && prev.state === state) prev.ended_at = p.ended_at;
    else out.push({ ...p, state });
  }
  return out;
}

// Periods of these devices that overlap [since, until) (ISO times).
export async function machinePeriods({ devices, since, until }) {
  const periods = await api.machinePeriods({ ids: devices.map((d) => d.id), since, until });
  return devices.flatMap((d) => {
    const mine = periods.filter((p) => p.device_id === d.id);
    return isMotorSignal(d) ? dropShortRuns(mine) : mine;
  });
}

// The period each machine is in now: Map of device id -> period.
export async function runNow(devices) {
  const now = new Map((await api.currentRun()).map((p) => [p.device_id, p]));
  await Promise.all(devices.filter((d) => isMotorSignal(d) && now.has(d.id)).map(async (d) => {
    // The short signals before it decide since when the machine is stopped
    const last = dropShortRuns((await api.lastPeriods({ deviceId: d.id })).reverse()).pop();
    if (last) now.set(d.id, last);
  }));
  return now;
}
