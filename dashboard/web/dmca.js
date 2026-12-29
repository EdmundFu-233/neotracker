"use strict";
const address = $("#address").textContent;
const template = () =>
  t(
    `要处理的种子（每行一个 info hash 或磁力链接）：


涉及的作品和权利人：


我的姓名和所代表的机构：
地址：
电话：
邮箱：

我善意相信，上述材料的使用未经版权所有者、其代理人或法律授权。
本通知中的信息准确无误。我愿承担伪证处罚的责任，声明我是被侵犯的专有权利的所有者，或已获授权代表其行事。

签名：
日期：
`,
    `Torrents to be blocked (one info hash or magnet link per line):


Copyrighted work and owner of the rights:


My name, and whom I represent:
Address:
Telephone:
Email:

I have a good faith belief that use of the material in the manner complained of is not authorized by the copyright owner, its agent, or the law.
The information in this notification is accurate, and under penalty of perjury, I am the owner of an exclusive right that is allegedly infringed, or authorized to act on behalf of the owner.

Signature:
Date:
`,
  );
function render() {
  translate();
  $("#template").textContent = template();
  $("#write").href =
    "mailto:" +
    address +
    "?subject=" +
    encodeURIComponent(t("DMCA 版权投诉", "DMCA notice")) +
    "&body=" +
    encodeURIComponent(template().replaceAll("\n", "\r\n"));
}
$("#copy-address").onclick = (e) =>
  copy(e.currentTarget, address, $("#address"));
$("#copy-template").onclick = (e) =>
  copy(e.currentTarget, template(), $("#template"));
render();
