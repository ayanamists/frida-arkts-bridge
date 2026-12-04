export class BridgeError extends Error {
  code: string;
  arktsName?: string;
  arktsCode?: string;
  arktsStack?: string;

  constructor(
    code: string,
    message: string,
    detail?: { arktsName?: string; arktsCode?: string; arktsStack?: string },
  ) {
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
