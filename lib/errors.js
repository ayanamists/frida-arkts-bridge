export class BridgeError extends Error {
  constructor(code, message, detail) {
    super(message);
    this.name = 'ArkTSBridgeError';
    this.code = code;
    if (detail && typeof detail === 'object') {
      if (detail.arktsName !== undefined) this.arktsName = detail.arktsName;
      if (detail.arktsCode !== undefined) this.arktsCode = detail.arktsCode;
      if (detail.arktsStack !== undefined) this.arktsStack = detail.arktsStack;
    }
  }
}
