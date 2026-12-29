const {chromium,webkit}=require("playwright");
const assert=require("node:assert/strict");
const url=process.argv[2], safari=process.env.ASTRA_WEBKIT==="1";
assert.match(url,/^http:\/\/127\.0\.0\.1:\d+\/$/);
(async()=>{
  const browser=safari?await webkit.launch():await chromium.launch({executablePath:process.env.CHROME||undefined,
    args:["--disable-background-networking","--no-proxy-server","--disable-component-update"]});
  try {
    const page=await browser.newPage({viewport:{width:1440,height:950}});
    const errors=[];
    page.setDefaultTimeout(6000);
    page.on("pageerror",e=>errors.push(e.message));
    page.on("response",r=>{if(r.status()>=400)errors.push([new URL(r.url()).pathname,r.status()]);});
    await page.route("**/*",r=>new URL(r.request().url()).origin===new URL(url).origin?r.continue():r.abort());
    await page.goto(url);
    await page.waitForSelector("#start:enabled");
    assert.match(await page.innerText("#cacheHint"), /4 MiB/);
    await page.selectOption("#rate","60");
    await page.click("#start");
    await page.waitForSelector("#cover",{state:"hidden"});
    for(const w of [240,480,960]) {
      await page.selectOption("#resolution",String(w));
      await page.waitForFunction(n=>document.getElementById("game").width===n,w);
    }
    await page.waitForFunction(()=>document.getElementById("events").textContent.includes("本地模拟"));
    await page.waitForFunction(()=>parseInt(document.getElementById("fps").textContent)>0);
    // The synthetic peer sent 9 saturation points. Ring five must be a
    // clockwise half circle. Ring four is complete, ring six is absent.
    await page.waitForFunction(()=>{
      const ctx=document.querySelector("#game").getContext("2d");
      const gold=x=>{
        const [r,g,b]=ctx.getImageData(x,624,1,1).data;
        return r>200 && g>120 && b<110;
      };
      return gold(790) && gold(785) && !gold(758) && !gold(753);
    });
    if(process.env.ASTRA_SHOT)await page.screenshot({path:process.env.ASTRA_SHOT});
    await page.locator("#game").focus();
    await page.keyboard.press("r");
    await page.waitForFunction(()=>document.getElementById("guide").textContent.includes("拆分"));
    await page.waitForSelector("#inventory:enabled");
    await page.waitForTimeout(250);
    const box=await page.locator("#game").boundingBox();
    await page.keyboard.down("Shift");
    await page.mouse.click(box.x+14*box.width/240,box.y+163*box.height/180);
    await page.keyboard.up("Shift");
    await page.waitForTimeout(250);
    await page.click("#inventory");
    await page.waitForFunction(()=>!document.getElementById("guide").textContent.includes("拆分"));
    await page.click("#settings");
    await page.waitForSelector("#keys[open]");
    await page.click("#close");
    for(const text of ["hello","/help"]) {
      await page.fill("#message",text);
      await page.click("#send");
      await page.waitForFunction(()=>document.getElementById("message").value==="");
      await page.waitForTimeout(250);
    }
    await page.click("#release");
    await page.waitForSelector("#start:enabled");
    assert.deepEqual(errors,[]);
    console.log(safari?"WebKit":"Chromium","real native session passed");
  } finally {await browser.close();}
})().catch(e=>{console.error(e);process.exitCode=1;});
