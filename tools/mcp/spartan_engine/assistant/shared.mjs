/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// the one run that is active, the agent's tool calls reach it through here

// commands run one after another, each waits for the queue it found
export const shared = { context: null, command_queue: Promise.resolve() };
