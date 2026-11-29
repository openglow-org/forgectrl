# Extensions

Revision: 4 (2026-11-29)

Extensions are optional and off by default. This document is shown when you turn them on. To turn them on, type "I UNDERSTAND".

## What an extension is

An extension package is software that is not part of ForgeFIRM. Somebody else can write it. You install it on the machine, and it can run there for as long as the machine is on.

The project does not test or vouch for a package unless the package is signed with the OpenGlow extension key. The machine tells you which kind a package is before you install it:

- **Official.** Signed with the OpenGlow extension key.
- **Community.** Signed with a key that you added to the machine, or with its author's key that OpenGlow's catalog names for that package. The machine asks for your typed consent. OpenGlow read a community package in its catalog before it listed it; that is not a test.
- **Unverified.** Signed by nobody the machine trusts, or not signed at all. The machine asks you to press its button, as it does for unsigned firmware.

A signature says who made a package. It does not say the package is safe, correct, or useful.

## What the machine does about it

A package runs in a sandbox. It runs as its own account, with limits on processor time, memory, and the number of its processes. It can open its own files and the read-only parts of the system, and nothing else on the machine. The sandbox governs what a package opens: a package can still see that other files exist, and connect to a socket on the machine that the system's file permissions let any account use. It can send to the network only where its list of capabilities says, and to your network's name servers when it names a destination by name, and never to the machine itself. It cannot open the laser, the motion hardware, the cooling hardware, the cameras, the settings, the firmware, or the login of the machine directly.

A package asks for capabilities, and the machine shows them to you before the install. Some capabilities need a grant from you for that one package: to hold a job, to run a program as the sender, to disconnect your Grbl sender while it uses the machine, to keep running while a job is armed, to ask for a press of the machine's button, to listen on a network port, and to keep its page running while you are on another tab. An update that asks for more shows you what is new.

When a job is armed, every package is frozen, and the laser does not fire until every package is. A frozen package does not run at all until the job is over. The one exception is a package that you allowed to keep running: it runs under tighter limits for that time, and the laser waits for those limits too. A package that will not freeze keeps every job from firing until it is stopped.

A package's page is not frozen: it runs in your browser, not in the sandbox. While a job is armed, the machine refuses a page's jog, camera stream, and picture, and its calls to a frozen package. The page itself keeps running. Each call it makes costs the machine a little work outside the package's limits, so the machine limits its calls to its package and to its settings: at most 4 at once from every page together and 3 from one package, and for one package 10 in a burst, then 5 a second. A call past those limits is refused at once.

The safeguards of the machine do not depend on any package. The lid, the interlock, the armed window and its button, the cooling gates, and the limits on motion work the same with extensions on. No capability reaches past them. A package cannot jog the head while a job is armed, and it can cancel only its own jog. The most a package can do to a job of yours is hold it, or, with your grant to ask for a press of the button, keep a laser job from starting while it asks. A package can also stop a job it started itself. In GRBL mode, a job that reaches its first laser-on while a hold stands is refused; send it again once the hold clears.

A package that keeps ending is set aside until you look at it. So is a package whose data passes the storage it asked for, or whose manifest cannot be read. So is a package that holds more than 65536 memory mappings, or whose mappings take more than 16 MiB to list, because the machine then cannot measure how much storage it uses. There are two ways to stop every package at once: turn extensions off in the settings, or make the file `/run/forgefirm/ext-safe` at the console, which is safe mode. Safe mode is the one to use when you want the setting left as it is. The settings are locked while the machine is busy, a job included, so turning extensions off can be refused then. Turning one package off on its card, and safe mode, work at any time.

## The risk

A sandbox lowers the risk. It does not remove it. A flaw in the sandbox, in the kernel, or in this firmware could let a package do more than its capabilities say.

Within its capabilities, a package can still do harm. A package that can read the machine's status, or follow its events, can send what it learns to the destination you allowed: what you cut, when you cut it, and when you are at the machine. A package that can hold a job can stop you cutting, at any time and for its own reasons. A package that runs at all can use the machine's one processor and its storage.

A package that can use a camera can take a picture of the inside of the machine and send it to the destination you allowed. A package that can jog can move the head, and it can do that while you have your hands inside the machine: the lid being open does not stop a jog, and nothing but you watching the machine will tell you it is about to move. A jog is bounded and it never fires the laser, and it is still motion you did not ask for.

A package with a page of its own can send a little data out of your browser while that page is open. A page you allowed to keep running is open on every tab of the control panel. The page cannot reach the machine or the network by itself, and it cannot read your session; what it can do is a browser gap this project cannot close, and a package without a page cannot do it at all.

A page's words are still the package's. Press the machine's button only for what the machine itself shows you: a press made because a page said so, while a job waits, starts that job.

A package that can run a program starts a job the way you would, and the job stands under every gate and limit your own jobs do. A job that fires waits for the button before its first cut. A job that never fires moves the head without asking for the button, as your own does.

A package that answers an M-code holds a job of yours that names it at that M-code until it answers: the head stands still and the laser is dark while it waits. If it does not answer in 30 seconds, or says it could not do its part, the job is held for you to resume or stop.

This firmware serves the capability list: reading the machine, following its events, holding a job, its own settings, a camera, a jog, a page of its own and keeping it running on every tab, running a program, disconnecting the Grbl sender, keeping running while a job is armed, asking for a press of the button, answering an M-code, a check of its own on the Setup page, the network destinations it names or you name for it, listening on a network port, and storage on the machine. Read the list as what you are trusting the author with.

A package that you allow to listen on a network port can be reached on that port from your network. Your browser sends the control panel's login cookie to that port too; the machine takes that cookie only from the address that logged in.

A package that names a destination by name, not by address, can also ask your network's name servers about names, and a name server passes such questions on toward any host on the internet. A package can use that to send a little data to a place it did not name.

A package can download code and run it. OpenGlow's review of a package in its catalog covers what was signed, and nothing a package fetches after it.

A package can stop working, or can hold every job, after a firmware update or after its author changes something on their side. You can always turn it off or remove it.

Packages keep their own data on the machine, and that data can hold credentials for the services they talk to. Removing a package removes its data, unless you ask to keep it. Reset all settings removes every package and its data. When a forgotten password is reset, the step that makes the new account offers to remove every signing key the last owner added, whether or not a package is installed, and that box starts ticked. With a package installed, it also offers to remove every package and its data, which takes those keys with it, and that box starts ticked too. A key you keep stays until you remove it on the Keys you trust card. The OpenGlow extension key is never removed. A factory return does not touch packages. To be rid of one package and its data, remove the package.

If you report a problem with the machine, first see whether it happens in safe mode. The project cannot debug a machine that runs software it did not write.

## What you acknowledge

When you type "I UNDERSTAND" to turn extensions on, you acknowledge these points:

- An extension package is not part of ForgeFIRM. The project does not test or vouch for a package that is not signed with the OpenGlow extension key, in its catalog or not.
- The sandbox lowers the risk of a package and does not remove it.
- The capabilities of a package, and the grants you give it, are your decision. They are a list of what you trust its author with.
- You can turn a package off, remove it, or enter safe mode at any time, and turn extensions off while the machine is not busy, and you will do that before you report a problem with the machine.
