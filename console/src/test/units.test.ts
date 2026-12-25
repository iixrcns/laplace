import { deltaToPico, epsToMicro, formatScaled, microToEps, parseScaled, toApiInt, UnitError } from '../lib/units';

describe('epsilon/delta unit conversion', () => {
  it('converts epsilon to micro units exactly', () => {
    expect(epsToMicro('1')).toBe(1_000_000n);
    expect(epsToMicro('0.1')).toBe(100_000n);
    expect(epsToMicro('0.000001')).toBe(1n);
    expect(epsToMicro('10.5')).toBe(10_500_000n);
    expect(epsToMicro(' 2,5 ')).toBe(2_500_000n);
    expect(epsToMicro('.5')).toBe(500_000n);
  });
  it('avoids floating point artifacts', () => {
    // 0.1 + 0.2 style values and 1.005*1e6 would break with Number math
    expect(epsToMicro('1.005')).toBe(1_005_000n);
    expect(epsToMicro('0.57')).toBe(570_000n);
    expect(deltaToPico('0.000000000001')).toBe(1n);
    expect(deltaToPico('1e-5')).toBe(10_000_000n);
    expect(deltaToPico('1.5E-6')).toBe(1_500_000n);
  });
  it('converts delta to pico units', () => {
    expect(deltaToPico('0.00001')).toBe(10_000_000n);
    expect(deltaToPico('1')).toBe(1_000_000_000_000n);
    expect(deltaToPico('0')).toBe(0n);
  });
  it('rejects too many decimals instead of rounding', () => {
    expect(() => epsToMicro('0.0000001')).toThrow(UnitError);
    expect(() => deltaToPico('0.0000000000001')).toThrow(UnitError);
    expect(epsToMicro('0.1000000')).toBe(100_000n); // trailing zeros are fine
  });
  it('rejects garbage and negatives', () => {
    for (const s of ['', 'abc', '-1', '1.2.3', '1e', '0x10']) expect(() => parseScaled(s, 6)).toThrow(UnitError);
  });
  it('formats back', () => {
    expect(microToEps(100_000)).toBe('0.1');
    expect(microToEps('10000000')).toBe('10');
    expect(microToEps(1)).toBe('0.000001');
    expect(microToEps(0)).toBe('0');
    expect(formatScaled(10_000_000n, 12)).toBe('0.00001');
  });
  it('round-trips', () => {
    for (const s of ['0.1', '3.141592', '0.000001', '12']) expect(microToEps(epsToMicro(s))).toBe(s);
  });
  it('guards the JSON number range', () => {
    expect(toApiInt(10n)).toBe(10);
    expect(() => toApiInt(2n ** 60n)).toThrow(UnitError);
  });
});
