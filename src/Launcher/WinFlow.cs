using System;
using System.IO;
using System.Text;
using System.Threading;
using System.Diagnostics;
using System.Drawing;
using System.Reflection;
using System.Security.Cryptography;
using System.Runtime.InteropServices;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Markup;
using System.Windows.Threading;
using Microsoft.Win32;
using Forms=System.Windows.Forms;
using Color=System.Drawing.Color;
using Image=System.Windows.Controls.Image;
using Media=System.Windows.Media;
[assembly:AssemblyTitle("WinFlow")]
[assembly:AssemblyProduct("WinFlow")]
[assembly:AssemblyVersion("2.0.0.0")]
[assembly:AssemblyInformationalVersion("2.0.0-beta")]
class WinFlow:IDisposable {
 const string cls="DesktopMotion.PersistentNativeRenderer.v1",runKey=@"Software\Microsoft\Windows\CurrentVersion\Run";
 static string home=AppDomain.CurrentDomain.BaseDirectory;
 string root=Path.Combine(home,"WinFlow.data"),exe,flags;
 static string command="\""+Assembly.GetExecutingAssembly().Location+"\" --tray";
 [DllImport("user32.dll",CharSet=CharSet.Unicode)] static extern IntPtr FindWindow(string c,string n);
 [DllImport("user32.dll",CharSet=CharSet.Unicode)] static extern IntPtr GetProp(IntPtr h,string name);
 [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr h,out int pid);
 [DllImport("user32.dll")] static extern bool PostMessage(IntPtr h,int m,IntPtr w,IntPtr l);
 [DllImport("user32.dll")] static extern bool SetProcessDpiAwarenessContext(IntPtr x);
 [DllImport("dwmapi.dll")] static extern int DwmSetWindowAttribute(IntPtr h,int attr,ref int v,int len);
 [DllImport("user32.dll")] static extern bool DestroyIcon(IntPtr h);
 static Stream Resource(string name){return Assembly.GetExecutingAssembly().GetManifestResourceStream(name);}
 static string Digest(Stream s){using(var h=SHA256.Create())return BitConverter.ToString(h.ComputeHash(s)).Replace("-","");}
 static void Save(string path,string value){
  var tmp=path+"."+Guid.NewGuid().ToString("N")+".tmp";
  try{File.WriteAllText(tmp,value,Encoding.ASCII);if(File.Exists(path))File.Replace(tmp,path,null);else File.Move(tmp,path);}
  finally{if(File.Exists(tmp))File.Delete(tmp);}
 }
 static string Read(string path){return File.Exists(path)?File.ReadAllText(path).Trim():"";}
 void Prepare(){
  Directory.CreateDirectory(root);
  flags=Path.Combine(root,"feature-flags.txt.v2");
  var dir=Path.Combine(root,"bin");Directory.CreateDirectory(dir);
  using(var s=Resource("engine")){
   string digest=Digest(s);s.Position=0;exe=Path.Combine(dir,"WinFlow-"+digest.Substring(0,12)+".exe");
   if(!File.Exists(exe)){
    var tmp=exe+"."+Guid.NewGuid().ToString("N")+".tmp";
    try{using(var output=File.Open(tmp,FileMode.CreateNew,FileAccess.Write))s.CopyTo(output);File.Move(tmp,exe);}
    finally{if(File.Exists(tmp))File.Delete(tmp);}
   }
   using(var file=File.OpenRead(exe))if(Digest(file)!=digest)throw new IOException("WinFlow could not verify its engine. Extract the app to a fresh folder.");
  }
 }
 static Icon Mark(bool paused){
  using(var b=new Bitmap(64,64))using(var g=Graphics.FromImage(b)){
   g.SmoothingMode=System.Drawing.Drawing2D.SmoothingMode.AntiAlias;
   using(var fill=new System.Drawing.Drawing2D.LinearGradientBrush(new Rectangle(0,0,64,64),paused?Color.SlateGray:Color.FromArgb(110,95,255),paused?Color.DarkSlateGray:Color.FromArgb(32,117,220),50f))g.FillEllipse(fill,1,1,62,62);
   using(var pen=new Pen(Color.White,6)){
    pen.StartCap=pen.EndCap=System.Drawing.Drawing2D.LineCap.Round;
    if(paused){g.DrawLine(pen,24,21,24,43);g.DrawLine(pen,40,21,40,43);}
    else for(int i=0;i<2;i++)g.DrawBezier(pen,13,28+12*i,25,6+12*i,36,44+12*i,51,21+12*i);
   }
   IntPtr h=b.GetHicon();try{using(var ico=Icon.FromHandle(h))return (Icon)ico.Clone();}finally{DestroyIcon(h);}
  }
 }
 Window win;Application app;Forms.NotifyIcon tray;Forms.ToolStripMenuItem toggle;Forms.ContextMenuStrip menu;
 DispatcherTimer poll=new DispatcherTimer();Process engine;Icon activeIcon,pausedIcon;
 bool stopping,restart,quitting,silent,testing;int count=3;string problem="";
 DateTime stopAt;bool? shownActive;
 T Get<T>(string n)where T:class{return (T)win.FindName(n);}
 CheckBox Check(string n){return Get<CheckBox>(n);}
 void Click(string n,Action fn){Get<Button>(n).Click+=delegate{Safe(fn);};}
 void Safe(Action fn){try{fn();}catch(Exception ex){problem=ex.Message;if(win.IsVisible)MessageBox.Show(win,ex.Message,"WinFlow",MessageBoxButton.OK,MessageBoxImage.Information);}Refresh();}
 void Open(string uri){Process.Start(new ProcessStartInfo(uri){UseShellExecute=true});}
 bool Startup(){return String.Equals(Registry.GetValue(@"HKEY_CURRENT_USER\"+runKey,"WinFlow",null) as string,command,StringComparison.OrdinalIgnoreCase);}
 void SetStartup(bool on){
  if(testing)throw new Exception("Test mode cannot change login settings.");
  try{
   using(var k=Registry.CurrentUser.CreateSubKey(runKey)){
    if(on)k.SetValue("WinFlow",command,RegistryValueKind.String);
    else if(Startup())k.DeleteValue("WinFlow",false);
   }
   if(Startup()!=on)throw new IOException("Could not save your startup preference.");
   Dismiss();
  }finally{Check("Startup").IsChecked=Startup();}
 }
 void Dismiss(){Save(Path.Combine(root,"asked"),"1");Check("Startup").Visibility=Visibility.Visible;Get<Border>("Ask").Visibility=Visibility.Collapsed;}
 void Features(){
  int f=0;foreach(string key in new[]{"Minimize","Overview","Switch"})f=(f<<1)|(Check(key).IsChecked==true?1:0);
  Save(flags,f.ToString());
 }
 void SetCount(int n){
  if(count!=n){Save(Path.Combine(root,"fingers"),n.ToString());count=n;if(engine!=null&&!stopping)Stop(true);}
  Get<Button>("Three").Background=Brush(n==3?"#4966DF":"#303B50");
  Get<Button>("Four").Background=Brush(n==4?"#4966DF":"#303B50");
  Get<TextBlock>("PadTitle").Text="1. Turn off Windows’ "+n+"-finger swipes";
  Get<TextBlock>("PadHelp").Text="Expand “"+(n==3?"Three":"Four")+"-finger gestures”. Set “Swipes” to “Nothing”. Leave “Taps” unchanged.";
 }
 static Media.Brush Brush(string hex){return (Media.Brush)new Media.BrushConverter().ConvertFromString(hex);}
 static readonly bool admin=new System.Security.Principal.WindowsPrincipal(System.Security.Principal.WindowsIdentity.GetCurrent()).IsInRole(System.Security.Principal.WindowsBuiltInRole.Administrator);
 void RestartAdmin(){
  if(testing||admin||quitting||stopping)return;
  try{
   var start=new ProcessStartInfo(Assembly.GetExecutingAssembly().Location,"--after-restart"){
    WorkingDirectory=home,UseShellExecute=true,Verb="runas"};
   using(var next=Process.Start(start)){if(next!=null)Quit();}
  }catch(System.ComponentModel.Win32Exception e){
   if(e.NativeErrorCode!=1223)throw;
   Get<TextBlock>("Mode").Text="Restart cancelled";
  }
 }
 void Show(){
  if(quitting)return;
  win.Show();win.WindowState=WindowState.Normal;win.Activate();
 }
 void Launch(){
  if(engine!=null||quitting)return;
  if(FindWindow(cls,null)!=IntPtr.Zero){problem="Stop the other copy before resuming.";return;}
  Prepare();
  problem="";stopping=false;
  engine=Process.Start(new ProcessStartInfo(exe,"--run"+(count==4?" --four-fingers":"")){WorkingDirectory=Path.GetDirectoryName(exe),UseShellExecute=false});
 }
 IntPtr Owned(){
  if(engine==null||engine.HasExited)return IntPtr.Zero;
  IntPtr h=FindWindow(cls,null);int pid;GetWindowThreadProcessId(h,out pid);
  return pid==engine.Id?h:IntPtr.Zero;
 }
 void Stop(bool again){
  restart=again;
  if(engine==null)return;
  stopping=true;stopAt=DateTime.UtcNow;
  IntPtr h=Owned();if(h!=IntPtr.Zero)PostMessage(h,16,IntPtr.Zero,IntPtr.Zero);
 }
 void Toggle(){if(stopping)return;if(engine==null)Launch();else Stop(false);}
 void Quit(){
  quitting=true;Stop(false);
  if(engine==null)app.Shutdown();
 }
 void Refresh(){
  if(engine!=null&&engine.HasExited){
   if(!stopping)problem="The engine closed. Select Resume to retry.";
   engine.Dispose();engine=null;stopping=false;
   if(quitting){app.Shutdown();return;}
   if(restart){restart=false;try{Launch();}catch(Exception e){problem=e.Message;}}
  }
  bool up=engine!=null;
  IntPtr h=Owned();
  if(stopping&&up){
   if(h!=IntPtr.Zero)PostMessage(h,16,IntPtr.Zero,IntPtr.Zero);
   if((DateTime.UtcNow-stopAt).TotalSeconds>8&&!engine.HasExited){
    try{engine.Kill();}catch(Exception e){problem=e.Message;}
   }
  }
  if(up!=shownActive){
   shownActive=up;tray.Icon=up?activeIcon:pausedIcon;
   toggle.Text=up?"Pause":"Resume";Get<Button>("Power").Content=toggle.Text;
  }
  toggle.Enabled=Get<Button>("Power").IsEnabled=!stopping;
  string title="Paused",detail=problem==""?"Gestures are off":problem;
  if(!up&&FindWindow(cls,null)!=IntPtr.Zero){title="Another copy is active";detail="Stop it before resuming WinFlow.";}
  bool ready=false;
  if(up){
   title=stopping?(restart?"Updating gesture…":"Pausing…"):"Starting…";detail="Connecting to the touchpad";
   if(h!=IntPtr.Zero&&!stopping){
    uint beat=(uint)GetProp(h,"DesktopMotion.Heartbeat.v1").ToInt64();
    int mask=(int)GetProp(h,"WinFlow.InputMask").ToInt64()-1;
    ready=mask>=0&&beat!=0&&unchecked((uint)Environment.TickCount-beat)<1800;
    if(ready){
     title="Running";detail="Precision touchpad connected";
     uint at=(uint)GetProp(h,"WinFlow.SampleTime").ToInt64();
     int code=(int)GetProp(h,"WinFlow.PadState").ToInt64()-1;
     if((mask&1)==0||GetProp(h,"WinFlow.PadPresent").ToInt64()!=2){title="Waiting for touchpad";detail="Connect a compatible Precision Touchpad.";}
     else if(at!=0&&unchecked((uint)Environment.TickCount-at)<1100)detail=code==11?"Horizontal swipe detected":code==12?"Vertical swipe detected":"Touchpad input detected";
     else if((mask&2)==0)detail="Windows is handling keyboard shortcuts.";
    }
   }
  }
  var label=Get<TextBlock>("Status");
  if(label.Text!=title){label.Text=title;Get<System.Windows.Shapes.Ellipse>("Lamp").Fill=Brush(ready&&title=="Running"?"#54E5BA":"#F9BC70");tray.Text="WinFlow · "+title;}
  Get<TextBlock>("Detail").Text=detail;
 }
 public WinFlow(Application a,bool hidden,bool test){
  app=a;silent=hidden;testing=test;
  if(testing)root=Path.Combine(home,"test-data");
  Prepare();
  using(var xml=Resource("ui"))win=(Window)XamlReader.Load(xml);
  activeIcon=Mark(false);pausedIcon=Mark(true);
  win.Icon=System.Windows.Interop.Imaging.CreateBitmapSourceFromHIcon(activeIcon.Handle,Int32Rect.Empty,System.Windows.Media.Imaging.BitmapSizeOptions.FromEmptyOptions());
  Get<Image>("Mark").Source=win.Icon;
  var fit=Get<Viewbox>("Fit");
  fit.MaxHeight=Math.Max(1,SystemParameters.WorkArea.Height-24);
  fit.MaxWidth=Math.Max(1,SystemParameters.WorkArea.Width-24);
  Click("Hide",delegate{win.Hide();});
  Get<DockPanel>("Header").MouseLeftButtonDown+=delegate(object sender,System.Windows.Input.MouseButtonEventArgs e){
   if(e.LeftButton==System.Windows.Input.MouseButtonState.Pressed)win.DragMove();
  };
  string preference=Path.Combine(root,"request-admin");
  var remember=Check("Remember");
  remember.IsChecked=Read(preference)=="1";
  remember.Click+=delegate{Safe(delegate{Save(preference,remember.IsChecked==true?"1":"0");});};
  Click("Elevate",RestartAdmin);
  if(admin){
   Get<Button>("Elevate").Visibility=Visibility.Collapsed;
   Get<TextBlock>("Mode").Text="Running as administrator";
   Get<TextBlock>("CompatText").Text="Swipes are enabled for apps running as administrator.";
   Check("Startup").IsEnabled=false;
  }
  int f;if(!int.TryParse(Read(flags),out f)||f<0||f>7)f=7;
  int i=1;
  foreach(string key in new[]{"Switch","Overview","Minimize"}){
   Check(key).IsChecked=(f&i)!=0;i*=2;Check(key).Click+=delegate{Safe(Features);};
  }
  Check("Startup").IsChecked=Startup();
  Check("Startup").Click+=delegate{Safe(delegate{SetStartup(Check("Startup").IsChecked==true);});};
  if(!admin&&Read(Path.Combine(root,"asked"))!="1"&&!Startup()){
   Check("Startup").Visibility=Visibility.Hidden;Get<Border>("Ask").Visibility=Visibility.Visible;
  }

  Click("Yes",delegate{SetStartup(true);});Click("No",Dismiss);
  Click("Pad",delegate{Open("ms-settings:devices-touchpad");});
  Click("Multi",delegate{Open("ms-settings:multitasking");});
  Click("Github",delegate{Open("https://github.com/HeatSeas/WinFlow");});
  Click("Three",delegate{SetCount(3);});Click("Four",delegate{SetCount(4);});
  count=Read(Path.Combine(root,"fingers"))=="4"?4:3;SetCount(count);
  Click("Power",Toggle);
  menu=new Forms.ContextMenuStrip();
  toggle=new Forms.ToolStripMenuItem("Resume");
  menu.Items.Add(toggle);menu.Items.Add("Exit",null,delegate{Quit();});
  toggle.Click+=delegate{Safe(Toggle);};
  tray=new Forms.NotifyIcon{Icon=pausedIcon,Text="WinFlow",ContextMenuStrip=menu,Visible=true};
  tray.DoubleClick+=delegate{Show();};
  win.Closing+=delegate(object sender,System.ComponentModel.CancelEventArgs e){if(!quitting){e.Cancel=true;win.Hide();}};
  win.SourceInitialized+=delegate{try{int dark=1;DwmSetWindowAttribute(new System.Windows.Interop.WindowInteropHelper(win).Handle,20,ref dark,4);}catch{}};
  a.SessionEnding+=delegate{quitting=true;Stop(false);};
  poll.Interval=TimeSpan.FromMilliseconds(350);
  poll.Tick+=delegate{Refresh();};
  if(!silent&&!testing)Show();
  if(!testing)Safe(Launch);
  Refresh();poll.Start();
 }
 void Require(bool ok,string msg){if(!ok)throw new Exception(msg);File.AppendAllText(Path.Combine(home,"test.log"),msg+" PASS\n");}
 async System.Threading.Tasks.Task WaitFor(Func<bool> done,string msg){
  for(int n=0;n<100;n++){Refresh();if(done()){Require(true,msg);return;}await System.Threading.Tasks.Task.Delay(100);}
  throw new Exception(msg+" timed out");
 }
 static bool uiOnly;
 public async void Exercise(){
  int rc=0;
  try{
   Require(!win.IsVisible&&menu.Items.Count==2,"silent tray and two items");
   Show();win.Close();Require(!win.IsVisible&&tray.Visible,"X hides");Show();Require(win.IsVisible,"restore");win.Hide();
   Show();win.UpdateLayout();double width=win.ActualWidth,height=win.ActualHeight;
   Dismiss();win.UpdateLayout();
   Require(width==win.ActualWidth&&height==win.ActualHeight&&win.ResizeMode==ResizeMode.NoResize,"fixed layout");
   Get<Button>("Hide").RaiseEvent(new RoutedEventArgs(Button.ClickEvent));
   Require(!win.IsVisible,"custom close to tray");
   foreach(bool on in new[]{true,false}){
    Check("Remember").IsChecked=on;Check("Remember").RaiseEvent(new RoutedEventArgs(Button.ClickEvent));
    Require(Read(Path.Combine(root,"request-admin"))==(on?"1":"0"),"remember admin "+on);
   }
   Require(Read(Path.Combine(root,"asked"))=="1","prompt dismissal");
   for(int f=0;f<=7;f++){
    Check("Switch").IsChecked=(f&1)!=0;Check("Overview").IsChecked=(f&2)!=0;Check("Minimize").IsChecked=(f&4)!=0;
    Features();Require(Read(flags)==f.ToString(),"feature flags "+f);
   }
   if(uiOnly){quitting=true;app.Shutdown(0);return;}
   for(int i=0;i<3;i++){
    toggle.PerformClick();
    await WaitFor(()=>Get<TextBlock>("Status").Text=="Running","resume "+i);
    Require(Owned()!=IntPtr.Zero&&GetProp(Owned(),"WinFlow.InputMask").ToInt64()==4,"touchpad and keyboard");
    if(i==0){int pid=engine.Id;SetCount(4);await WaitFor(()=>engine!=null&&engine.Id!=pid&&Get<TextBlock>("Status").Text=="Running","change to four fingers");Require(Read(Path.Combine(root,"fingers"))=="4","finger preference");}
    toggle.PerformClick();
    await WaitFor(()=>engine==null&&FindWindow(cls,null)==IntPtr.Zero,"full pause "+i);
   }
   SetCount(3);Require(toggle.Text=="Resume","tray reset");
  }catch(Exception e){File.AppendAllText(Path.Combine(home,"test.log"),e.ToString());rc=1;}
  quitting=true;app.Shutdown(rc);
 }
 public void Dispose(){
  poll.Stop();tray.Visible=false;tray.Dispose();menu.Dispose();
  if(engine!=null){
   Stop(false);
   if(!engine.WaitForExit(3500)&&!engine.HasExited)engine.Kill();
   engine.Dispose();
  }
  activeIcon.Dispose();pausedIcon.Dispose();
 }
 [STAThread] public static int Main(string[] args){
  bool hidden=Array.IndexOf(args,"--tray")>=0;
  bool testing=Array.IndexOf(args,"--self-test")>=0 && File.Exists(Path.Combine(home,"test-fixture.flag"));
  try{
   try{SetProcessDpiAwarenessContext(new IntPtr(-4));}catch{}
   if(Array.IndexOf(args,"--after-restart")>=0){
    var deadline=DateTime.UtcNow.AddSeconds(14);
    while(DateTime.UtcNow<deadline){
     EventWaitHandle existing;
     if(!EventWaitHandle.TryOpenExisting(@"Local\WinFlow.Settings.v2",out existing))break;
     existing.Dispose();Thread.Sleep(120);
    }
   }
   uiOnly=testing&&Array.IndexOf(args,"--ui-only")>=0;
   bool first;
   using(var wake=new EventWaitHandle(false,EventResetMode.AutoReset,uiOnly?"WinFlow.Isolated.UI":@"Local\WinFlow.Settings.v2",out first)){
    if(!first){if(!hidden&&!testing)wake.Set();return testing?2:0;}
    if(!testing&&!admin&&Array.IndexOf(args,"--after-restart")<0&&Read(Path.Combine(home,"WinFlow.data","request-admin"))=="1"){
     try{
      var start=new ProcessStartInfo(Assembly.GetExecutingAssembly().Location,"--after-restart"+(hidden?" --tray":"")){WorkingDirectory=home,UseShellExecute=true,Verb="runas"};
      if(Process.Start(start)!=null)return 0;
     }catch(System.ComponentModel.Win32Exception){ /* Continue with standard permissions. */ }
    }
    var app=new Application{ShutdownMode=ShutdownMode.OnExplicitShutdown};
    using(var flow=new WinFlow(app,hidden,testing)){
     var wait=ThreadPool.RegisterWaitForSingleObject(wake,delegate(object state,bool timeout){app.Dispatcher.BeginInvoke(new Action(flow.Show));},null,-1,false);
     if(testing)app.Dispatcher.BeginInvoke(new Action(flow.Exercise));
     try{return app.Run();}finally{wait.Unregister(null);}
    }
   }
  }catch(Exception e){if(testing)File.WriteAllText(Path.Combine(home,"error.log"),e.ToString());else if(!hidden)MessageBox.Show("WinFlow needs its own writable folder.\n\n"+e.Message,"WinFlow");return 1;}
 }
}

