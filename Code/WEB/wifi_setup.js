(() => {
  'use strict';

  const serviceId = '066a1000-d39c-46f4-8e9d-8ae5030b7601';
  const writeId = '066a1001-d39c-46f4-8e9d-8ae5030b7601';
  const statusId = '066a1002-d39c-46f4-8e9d-8ae5030b7601';
  const infoId = '066a1003-d39c-46f4-8e9d-8ae5030b7601';
  const manualDisconnectKey = 'planko.gatewayWifi.manualDisconnect';
  const form = document.getElementById('gatewayWifiForm');
  const ssidInput = document.getElementById('gatewayWifiSsid');
  const passwordInput = document.getElementById('gatewayWifiPassword');
  const brokerInput = document.getElementById('gatewayWifiBrokerIp');
  const brokerLink = document.getElementById('gatewayWifiBrokerLink');
  const submit = document.getElementById('gatewayWifiSubmit');
  const choose = document.getElementById('gatewayWifiChoose');
  const connectControls = document.getElementById('gatewayWifiConnect');
  const linkStatus = document.getElementById('gatewayWifiLinkStatus');
  const status = document.getElementById('gatewayWifiStatus');
  const panel = document.getElementById('gatewayWifiPanel');
  const open = document.getElementById('gatewayWifiOpen');
  const usbButton = document.getElementById('gatewayWifiUsb');
  const usbSetup = document.getElementById('gatewayWifiUsbSetup');
  const usbRetry = document.getElementById('gatewayWifiUsbRetry');
  const disconnectButton = document.getElementById('gatewayWifiDisconnect');
  const current = document.getElementById('gatewayWifiCurrent');
  const bluetooth = window.isSecureContext && navigator.bluetooth;
  const serial = window.isSecureContext && navigator.serial;

  open.addEventListener('click', () => {
    panel.open = true;
    (submit.disabled ? (choose.disabled ? usbButton : choose) : ssidInput).focus();
  });
  panel.addEventListener('toggle', () => open.setAttribute('aria-expanded', String(panel.open)));

  function isBrokerIp(value) {
    const octets = value.split('.');
    return octets.length === 4 && value !== '0.0.0.0' &&
      octets.every(octet => /^(0|[1-9]\d{0,2})$/.test(octet) && Number(octet) <= 255);
  }

  let device;
  let writer;
  let result;
  let connecting = false;
  let sending = false;
  let usb;
  let usbRetryPort;
  let usbBusy = false;
  let reconnecting = false;
  const edited = new Set();
  for (const input of [ssidInput, brokerInput]) input.addEventListener('input', () => edited.add(input));

  function rememberManualDisconnect(value) {
    try {
      if (value) localStorage.setItem(manualDisconnectKey, '1');
      else localStorage.removeItem(manualDisconnectKey);
    } catch { /* Storage blocked: only auto-reconnect on load is affected. */ }
  }

  function manuallyDisconnected() {
    try { return localStorage.getItem(manualDisconnectKey) === '1'; } catch { return false; }
  }

  const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));

  function isConnected() {
    return !!(device?.gatt?.connected && writer && result);
  }

  function updateConnection() {
    const connected = isConnected();
    linkStatus.textContent = !bluetooth ? 'BLE ใช้ไม่ได้ในหน้านี้' : connected
      ? `BLE เชื่อมต่ออยู่ · ${device.name || 'Gateway'}`
      : connecting || reconnecting ? 'BLE Gateway กำลังเชื่อมต่อ…' : 'BLE Gateway ยังไม่ได้เชื่อมต่อ';
    connectControls.hidden = !bluetooth || connected;
    choose.disabled = !bluetooth || connected || connecting || reconnecting || sending;
    disconnectButton.hidden = !bluetooth || !(connected || reconnecting);
    disconnectButton.disabled = sending;
    usbButton.disabled = !serial || usbBusy || sending;
    usbButton.textContent = usb ? 'ตัดการเชื่อมต่อ USB' : 'เชื่อมต่อผ่าน USB (COM)';
    usbSetup.hidden = usb?.state !== 'setup_required';
    usbSetup.disabled = usbBusy || sending;
    usbRetry.hidden = !usbRetryPort;
    usbRetry.disabled = usbBusy || sending;
    submit.disabled = sending || usbBusy || (usb ? usb.state !== 'ready' : !connected);
  }

  async function closeUsb(connection) {
    if (usb === connection) usb = null;
    try { await connection.reader.cancel(); } catch { /* Port already removed. */ }
    await connection.reading;
  }

  async function monitorUsb(connection) {
    const decoder = new TextDecoder();
    let line = '';
    try {
      for (;;) {
        const {value, done} = await connection.reader.read();
        if (done) break;
        line += decoder.decode(value, {stream: true});
        let newline;
        while ((newline = line.indexOf('\n')) !== -1) {
          const message = line.slice(0, newline).trim();
          line = line.slice(newline + 1);
          if (message.startsWith('WIFI_CONFIG ')) {
            connection.onStatus?.(message.slice(12));
          } else if (message.includes('[WIFI-SETUP] BLE device:') || message.includes('[PlanKO GATEWAY]')) {
            connection.gatewaySeen = true;
          }
        }
        if (line.length > 1024) line = '';
      }
    } catch {
      // The reader rejects when Windows removes the COM port.
    } finally {
      connection.reader.releaseLock();
      connection.onStatus?.('disconnected');
      if (usb === connection) {
        usb = null;
        updateConnection();
        if (!sending) status.textContent = 'USB ถูกตัดการเชื่อมต่อ';
      }
      try { await connection.port.close(); } catch { /* Port already closed or removed. */ }
    }
  }

  async function writeUsb(connection, command) {
    const writer = connection.port.writable.getWriter();
    try {
      await writer.write(new TextEncoder().encode(command + '\n'));
    } finally {
      writer.releaseLock();
    }
  }

  async function requestUsb(connection, command, timeout) {
    let timer;
    const reply = new Promise(resolve => {
      timer = setTimeout(() => resolve('timeout'), timeout);
      connection.onStatus = value => {
        if (value !== 'working') resolve(value);
      };
    });
    try {
      await writeUsb(connection, command);
      return await reply;
    } finally {
      connection.onStatus = null;
      clearTimeout(timer);
    }
  }

  async function probeUsb(connection) {
    status.textContent = 'เปิดพอร์ต USB แล้ว · กำลังรอ Gateway ตอบคำสั่งตั้งค่า…';
    for (let attempt = 0; attempt < 3; attempt++) {
      connection.state = await requestUsb(connection, 'WIFICONFIG?', 1500);
      if (connection.state !== 'timeout' || usb !== connection) break;
    }
    if (connection.state === 'ready') {
      status.textContent = 'USB พร้อมส่งค่า Wi-Fi · กรอกข้อมูลแล้วกดส่งค่า';
    } else if (connection.state === 'setup_required') {
      status.textContent = 'เชื่อมต่อ USB แล้ว · กดเข้าโหมดตั้งค่าผ่าน USB';
    } else if (connection.state === 'disabled') {
      await closeUsb(connection);
      status.textContent = 'เฟิร์มแวร์ใช้โปรไฟล์ Wi-Fi แบบคงที่ · คืนพอร์ต USB แล้ว';
    } else if (connection.state === 'timeout') {
      usbRetryPort = connection.port;
      await closeUsb(connection);
      status.textContent = connection.gatewaySeen
        ? 'Gateway ไม่ตอบคำสั่งตั้งค่า Wi-Fi · คืนพอร์ต USB แล้ว อัปโหลดเฟิร์มแวร์ gateway แล้วตรวจสอบอีกครั้ง'
        : 'Gateway ไม่ตอบ · คืนพอร์ต USB แล้ว ตรวจว่าเลือก COM10 และใช้เฟิร์มแวร์ gateway รุ่นที่รองรับ USB';
    }
  }

  async function openUsb(port) {
    await port.open({baudRate: 115200});
    try {
      await port.setSignals({dataTerminalReady: true, requestToSend: false});
      if (!port.readable || !port.writable) throw new Error('พอร์ต USB ไม่พร้อมใช้งาน');
      const connection = {port, reader: port.readable.getReader()};
      usb = connection;
      connection.reading = monitorUsb(connection);
      await probeUsb(connection);
    } catch (error) {
      if (usb?.port === port) await closeUsb(usb);
      else if (port.readable) {
        try { await port.close(); } catch { /* Port already removed. */ }
      }
      throw error;
    }
  }

  usbButton.addEventListener('click', async () => {
    if (usbButton.disabled) return;
    usbBusy = true;
    updateConnection();
    try {
      if (usb) {
        await closeUsb(usb);
        status.textContent = 'คืนพอร์ต USB แล้ว';
        return;
      }
      const port = await serial.requestPort({filters: [{usbVendorId: 0x303a, usbProductId: 0x1001}]});
      usbRetryPort = null;
      await openUsb(port);
    } catch (error) {
      status.textContent = error.name === 'NotFoundError' ? 'ยังไม่ได้เลือกพอร์ต USB'
        : `ทดสอบ USB ไม่สำเร็จ · ปิด Serial Monitor แล้วลองอีกครั้ง · ${error.message}`;
    } finally {
      usbBusy = false;
      updateConnection();
    }
  });

  usbRetry.addEventListener('click', async () => {
    if (usbRetry.disabled || !usbRetryPort || usb) return;
    const port = usbRetryPort;
    usbRetryPort = null;
    usbBusy = true;
    updateConnection();
    try {
      await openUsb(port);
    } catch (error) {
      usbRetryPort = port;
      status.textContent = `ตรวจสอบ USB ไม่สำเร็จ · ${error.message}`;
    } finally {
      usbBusy = false;
      updateConnection();
    }
  });

  usbSetup.addEventListener('click', async () => {
    if (usbSetup.disabled || usb?.state !== 'setup_required') return;
    const connection = usb;
    usbBusy = true;
    updateConnection();
    try {
      await writeUsb(connection, 'WIFISETUP');
      await new Promise(resolve => setTimeout(resolve, 3200));
      if (usb === connection) await probeUsb(connection);
      else status.textContent = 'Gateway กำลังเริ่มใหม่ · กดเชื่อมต่อผ่าน USB อีกครั้ง';
    } catch (error) {
      status.textContent = `เข้าโหมดตั้งค่าผ่าน USB ไม่สำเร็จ · ${error.message}`;
    } finally {
      usbBusy = false;
      updateConnection();
    }
  });

  async function connectGateway(gateway) {
    device = gateway;
    const wasConnected = gateway.gatt.connected;
    try {
      const server = wasConnected ? gateway.gatt : await gateway.gatt.connect();
      const service = await server.getPrimaryService(serviceId);
      const writeCharacteristic = await service.getCharacteristic(writeId);
      const statusCharacteristic = await service.getCharacteristic(statusId);
      if (!server.connected) throw new Error('BLE หลุดระหว่างเชื่อมต่อ Gateway');

      writer = writeCharacteristic;
      result = statusCharacteristic;
      if (!gateway.plankoListening) {
        gateway.plankoListening = true;
        gateway.addEventListener('gattserverdisconnected', () => onGatewayDisconnected(gateway));
      }
      await showCurrentSettings(service);
      status.textContent = 'แก้ไขชื่อ Wi-Fi / รหัสผ่าน / IP Broker แล้วกดส่งค่าไปยัง Gateway ได้ทุกเมื่อ';
    } catch (error) {
      if (!wasConnected && gateway.gatt.connected) gateway.gatt.disconnect();
      throw error;
    }
  }

  function onGatewayDisconnected(gateway) {
    if (device !== gateway || gateway.gatt.connected) return;
    writer = result = null;
    updateConnection();
    if (reconnecting || usb || sending) return;
    status.textContent = manuallyDisconnected()
      ? 'ยกเลิกการเชื่อมต่อ BLE แล้ว · กดเลือก Gateway เพื่อเชื่อมต่อใหม่'
      : 'BLE หลุด · กดเลือก Gateway อีกครั้ง';
  }

  // Shows the SSID and MQTT broker the Gateway uses now and fills the form
  // with them, without overwriting what the user already typed.
  async function showCurrentSettings(service) {
    let info;
    try {
      const characteristic = await service.getCharacteristic(infoId);
      info = new TextDecoder().decode(await characteristic.readValue());
    } catch {
      current.hidden = true; // Older firmware without the info characteristic.
      return;
    }
    const [ssid = '', broker = ''] = info.split('\0');
    current.textContent = ssid
      ? `ค่าปัจจุบันของ Gateway · Wi-Fi: ${ssid} · MQTT Broker: ${broker || '-'}`
      : `Gateway ยังไม่มี Wi-Fi ที่บันทึกไว้ · MQTT Broker: ${broker || '-'}`;
    current.hidden = false;
    if (ssid && !edited.has(ssidInput)) ssidInput.value = ssid;
    if (broker && !edited.has(brokerInput)) brokerInput.value = broker;
  }

  // Verify the saved settings after restart, then release the setup link
  // so normal streaming does not keep an extra BLE connection open.
  async function reconnectAfterRestart(gateway) {
    reconnecting = true;
    updateConnection();
    try {
      await sleep(5000);
      for (let attempt = 1; attempt <= 10 && reconnecting && device === gateway; attempt++) {
        status.textContent = `Gateway กำลังเริ่มใหม่ · กำลังเชื่อมต่อ BLE อีกครั้ง (ครั้งที่ ${attempt})…`;
        try {
          await connectGateway(gateway);
          if (!reconnecting) { // User pressed disconnect meanwhile.
            gateway.gatt.disconnect();
            return;
          }
          gateway.gatt.disconnect();
          writer = result = null;
          status.textContent = 'ตรวจค่าหลังเริ่มใหม่แล้ว · ปิด BLE ตั้งค่าเพื่อให้ Gateway รับข้อมูล Node · กดเลือก Gateway เมื่อต้องการแก้ค่าอีกครั้ง';
          return;
        } catch {
          await sleep(3000);
        }
      }
      if (reconnecting) status.textContent = 'บันทึกค่าแล้ว แต่ยังเชื่อมต่อ BLE กลับไม่ได้ · กดเลือก Gateway อีกครั้ง';
    } finally {
      reconnecting = false;
      updateConnection();
    }
  }

  disconnectButton.addEventListener('click', () => {
    if (disconnectButton.disabled) return;
    rememberManualDisconnect(true);
    reconnecting = false;
    if (device?.gatt?.connected) device.gatt.disconnect();
    writer = result = null;
    current.hidden = true;
    status.textContent = 'ยกเลิกการเชื่อมต่อ BLE แล้ว · กดเลือก Gateway เพื่อเชื่อมต่อใหม่';
    updateConnection();
  });

  async function restoreConnection() {
    if (typeof bluetooth?.getDevices !== 'function' || manuallyDisconnected()) return;
    connecting = true;
    updateConnection();
    try {
      const devices = await bluetooth.getDevices();
      const gateways = devices.filter(gateway => gateway.gatt && gateway.name?.startsWith('PlanKO Setup'));
      const active = gateways.filter(gateway => gateway.gatt.connected);
      // Opening the monitor alone should not create a setup connection.
      if (active.length === 1) await connectGateway(active[0]);
    } catch {
      status.textContent = 'กดเลือก Gateway ผ่าน BLE เพื่อเชื่อมต่อ';
    } finally {
      connecting = false;
      updateConnection();
    }
  }

  updateConnection();
  if (!bluetooth && !serial) status.textContent = 'เปิดหน้านี้ผ่าน localhost หรือ HTTPS ใน Chrome หรือ Edge เพื่อใช้ BLE หรือ USB';
  void restoreConnection();
  choose.addEventListener('click', async () => {
    if (choose.disabled) return;
    connecting = true;
    brokerLink.hidden = true;
    updateConnection();
    status.textContent = 'กำลังค้นหา PlanKO Setup…';
    try {
      const gateway = await bluetooth.requestDevice({
        filters: [{ services: [serviceId] }, { namePrefix: 'PlanKO Setup' }],
        optionalServices: [serviceId]
      });
      rememberManualDisconnect(false);
      status.textContent = 'กำลังเชื่อมต่อ BLE กับ Gateway…';
      await connectGateway(gateway);
      ssidInput.focus();
    } catch (error) {
      status.textContent = error.name === 'NotFoundError'
        ? 'ยังไม่ได้เลือก Gateway · ถ้าไม่เห็น PlanKO Setup ให้ตรวจว่าอัปโหลดเฟิร์มแวร์ใหม่แล้ว หรือกด BOOT ค้าง 2 วินาทีแล้วปล่อย'
        : error.message;
    } finally {
      connecting = false;
      updateConnection();
    }
  });

  form.addEventListener('submit', async event => {
    event.preventDefault();
    if (submit.disabled) return;

    const usbConnection = usb;
    const writeCharacteristic = writer;
    const statusCharacteristic = result;
    const encoder = new TextEncoder();
    const ssid = encoder.encode(ssidInput.value);
    const password = encoder.encode(passwordInput.value);
    const brokerIp = brokerInput.value.trim();
    brokerLink.hidden = true;
    if (!ssid.length || ssid.length > 32) {
      status.textContent = 'ชื่อ Wi-Fi ต้องมีความยาว 1–32 ไบต์';
      return;
    }
    if ((password.length && password.length < 8) || password.length > 64 ||
        (password.length === 64 && !/^[a-f\d]{64}$/i.test(passwordInput.value))) {
      status.textContent = 'ใช้รหัสผ่าน 8–63 ไบต์, รหัสเลขฐานสิบหก 64 ตัว หรือเว้นว่าง (ใช้รหัสเดิมของ SSID เดิม / Wi-Fi แบบเปิด)';
      return;
    }
    if (brokerIp && !isBrokerIp(brokerIp)) {
      status.textContent = 'กรอก IPv4 ของเครื่องที่เปิด Mosquitto เช่น 192.168.1.20 หรือเว้นว่างเพื่อใช้ IP เดิม';
      return;
    }

    sending = true;
    updateConnection();
    let stage = usbConnection ? 'ส่งค่าผ่าน USB' : 'เริ่มส่งค่าผ่าน BLE';
    try {
      const broker = encoder.encode(brokerIp);
      const payload = new Uint8Array(ssid.length + password.length + 1 + (broker.length ? broker.length + 1 : 0));
      payload.set(ssid);
      payload.set(password, ssid.length + 1);
      if (broker.length) payload.set(broker, ssid.length + password.length + 2);
      let usbReply;
      if (usbConnection) {
        const hex = Array.from(payload, byte => byte.toString(16).padStart(2, '0')).join('');
        status.textContent = 'กำลังส่งค่าผ่าน USB และรอ Gateway ลองเชื่อมต่อ Wi-Fi…';
        usbReply = await requestUsb(usbConnection, `WIFICONFIG ${hex}`, 35000);
        if (usbReply === 'disconnected') throw new Error('พอร์ต USB ถูกตัดการเชื่อมต่อ');
        if (usbReply === 'timeout') throw new Error('Gateway ไม่ตอบผลการตั้งค่าผ่าน USB');
      } else {
        status.textContent = 'กำลังเตรียมส่งค่าผ่าน BLE…';
        await writeCharacteristic.writeValueWithResponse(Uint8Array.of(0));
        stage = 'ส่งค่าผ่าน BLE';
        status.textContent = 'กำลังส่งค่า Wi-Fi ไปยัง Gateway…';
        for (let offset = 0; offset < payload.length; offset += 19) {
          const data = payload.subarray(offset, offset + 19);
          const chunk = new Uint8Array(data.length + 1);
          chunk[0] = 1;
          chunk.set(data, 1);
          await writeCharacteristic.writeValueWithResponse(chunk);
        }
        await writeCharacteristic.writeValueWithResponse(Uint8Array.of(2));
      }

      stage = 'รอผลจาก Gateway';
      status.textContent = 'Gateway กำลังลองเชื่อมต่อ Wi-Fi…';
      const decoder = new TextDecoder();
      const deadline = performance.now() + 28000;
      while (performance.now() < deadline) {
        const response = usbConnection ? usbReply : decoder.decode(await statusCharacteristic.readValue()).replace(/\0+$/, '');
        if (response.startsWith('ok:')) {
          passwordInput.value = '';
          edited.clear();
          status.textContent = `บันทึกแล้ว · Gateway ได้ IP ${response.slice(3)} และกำลังเริ่มใหม่`;
          if (brokerIp) {
            const monitorUrl = new URL(window.location.href);
            monitorUrl.searchParams.set('broker', brokerIp);
            brokerLink.href = monitorUrl.href;
            brokerLink.hidden = false;
          }
          if (usbConnection && usb === usbConnection) {
            await closeUsb(usbConnection);
          } else if (!usbConnection) {
            void reconnectAfterRestart(device);
          }
          return;
        }
        if (response === 'wifi_failed') throw new Error('Gateway ต่อ Wi-Fi ไม่สำเร็จ ลองตรวจชื่อและรหัสผ่าน');
        if (response === 'save_failed') throw new Error('Gateway บันทึกค่า Wi-Fi ไม่สำเร็จ');
        if (response === 'invalid' || response === 'retry') throw new Error('Gateway รับข้อมูลไม่ครบ ลองส่งอีกครั้ง');
        if (usbConnection) throw new Error('Gateway ส่งผลการตั้งค่าที่ไม่รู้จัก');
        await new Promise(resolve => setTimeout(resolve, 400));
      }
      throw new Error('รอผลการตั้งค่า Wi-Fi นานเกินไป');
    } catch (error) {
      if (usbConnection) {
        status.textContent = error.message;
      } else if (!isConnected()) {
        status.textContent = `BLE หลุดระหว่าง${stage} · เชื่อมต่อ Gateway แล้วลองใหม่ หากยังขอ PIN ให้ลบการจับคู่ PlanKO Setup เดิมใน Windows แล้วเชื่อมต่อใหม่`;
      } else if (/not permitted/i.test(error.message)) {
        status.textContent = 'Windows ยังจำโครงสร้าง BLE ของ Gateway รุ่นเก่า · ไปที่ Settings > Bluetooth & devices ลบ PlanKO Setup ออก แล้วกดเลือก Gateway และจับคู่ใหม่';
      } else if (/authenticat|authoriz|not paired|permission/i.test(error.message)) {
        status.textContent = 'เชื่อมต่อ BLE ไม่สำเร็จ ลบการจับคู่ PlanKO Setup เดิมใน Windows แล้วเชื่อมต่อใหม่';
      } else {
        status.textContent = stage === 'รอผลจาก Gateway' ? error.message : `${stage}ไม่สำเร็จ · ${error.message}`;
      }
    } finally {
      sending = false;
      updateConnection();
    }
  });
})();
