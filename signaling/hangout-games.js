"use strict";

// The games of a Hangout, in menu order. The apps show this list as it is, so a
// new game needs no new app: put its page in games/<id>.html, add a line here
// and update the server.
const HANGOUT_GAMES = Object.freeze([
  { id: "battleships", name: "Battleships", maxPlayers: 8 },
  { id: "three-card-stud", name: "3 Life 3 Card Stud", maxPlayers: 8 },
  { id: "yaniv", name: "Yaniv", maxPlayers: 8 },
]);

const findHangoutGame = (id) => HANGOUT_GAMES.find((game) => game.id === id);

module.exports = { HANGOUT_GAMES, findHangoutGame };
