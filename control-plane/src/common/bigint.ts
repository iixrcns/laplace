// BigInt budgets are serialized as JSON numbers when safe, else as decimal strings.
export function installBigIntJson() {
  (BigInt.prototype as any).toJSON = function (this: bigint) {
    const n = Number(this);
    return Number.isSafeInteger(n) ? n : this.toString();
  };
}
