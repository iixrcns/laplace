import { exceedsBudget } from '../pages/dpo/Approvals';
import type { Budget } from '../lib/types';

const budget = (epsRemaining: string, deltaRemaining = '1000'): Budget => ({
  epsilonTotalMicro: '10000000', epsilonSpentMicro: '0', deltaTotalPico: '1000', deltaSpentPico: '0',
  epsilonRemainingMicro: epsRemaining, deltaRemainingPico: deltaRemaining,
});

describe('exceedsBudget', () => {
  it('flags a cost above the remaining epsilon', () => {
    expect(exceedsBudget({ epsilonCostMicro: '3000000', deltaCostPico: '0' }, budget('499999'))).toBe(true);
  });
  it('accepts a cost equal to the remaining epsilon', () => {
    expect(exceedsBudget({ epsilonCostMicro: 499999, deltaCostPico: 0 }, budget('499999'))).toBe(false);
  });
  it('flags a delta cost above the remaining delta', () => {
    expect(exceedsBudget({ epsilonCostMicro: '1', deltaCostPico: '2000' }, budget('5000000', '1000'))).toBe(true);
  });
});
