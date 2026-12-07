'use strict';
const { WebSocketServer } = require('ws');
const server = new WebSocketServer({ host: '127.0.0.1', port: Number(process.argv[2]), perMessageDeflate: false });
server.on('connection', (socket, request) => {
    request.socket.setNoDelay(true);
    socket.on('error', () => socket.terminate());
    socket.on('message', (message, binary) => socket.send(message, { binary }));
});
