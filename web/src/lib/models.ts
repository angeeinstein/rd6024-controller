/* The RD60xx family as the UI needs it: ratings and display resolution per model (PLAN D3: the
   whole family). The firmware's model table (register 0) is the authority; this only picks the
   number of decimals and the step sizes, with the RD6024's as the default. */

export interface ModelInfo {
  v_max: number;
  i_max: number;
  p_max: number;
  /** decimals of the voltage and current readings and setpoints */
  v_dig: number;
  i_dig: number;
}

const MODELS: Record<string, ModelInfo> = {
  RD6006: { v_max: 60, i_max: 6, p_max: 360, v_dig: 2, i_dig: 3 },
  RD6006P: { v_max: 60, i_max: 6, p_max: 360, v_dig: 3, i_dig: 4 },
  RD6012: { v_max: 60, i_max: 12, p_max: 720, v_dig: 2, i_dig: 2 },
  RD6012P: { v_max: 60, i_max: 12, p_max: 720, v_dig: 3, i_dig: 4 },
  RD6018: { v_max: 60, i_max: 18, p_max: 1080, v_dig: 2, i_dig: 2 },
  RD6024: { v_max: 60, i_max: 24, p_max: 1440, v_dig: 2, i_dig: 2 },
  RD6030: { v_max: 60, i_max: 30, p_max: 1800, v_dig: 2, i_dig: 2 },
};

export const MODEL_NAMES = Object.keys(MODELS);

export function modelInfo(name: string | null | undefined): ModelInfo {
  if (name) {
    const key = name.toUpperCase().replace(/-W$/, '');
    if (MODELS[key]) return MODELS[key];
  }
  return MODELS.RD6024;
}
